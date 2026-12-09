#pragma once
#include "render/instanced_renderer.h"
#include "physics/water_simulation.h"

#include <algorithm>
#include <cmath>
#include <span>

#include <android/log.h>

namespace ae::platform::android {

using render::InstancedRenderer;
// Sample owner only. Engine physics and renderer do not know these bodies.
class OceanValidation final {
public:
  ~OceanValidation() { shutdown(); }
  void shutdown() {
    simulation_.reset();
    if (physics_) AetherPhysics_DestroyWorld(physics_);
    physics_ = nullptr;
    previous_ = -1;
    previousSimulationTime_ = 0.0;
    nextTelemetrySimulationTime_ = 0.0;
    spectralMirrors_.clear();
    spectralMirrorConfigured_ = false;
    spectralMirrorRevision_ = 0;
    wakeEmitter_.reset();
    boatDraws_.clear();
  }
  bool update(InstancedRenderer &renderer, double wallTime, float &renderTime,
              float density, bool paused, float bodyRippleGain,
              const renderer::WaterWakeSettings &wakeSettings) {
    const bool spectral = renderer.waterProviderStatus() == 2;
    if (spectral) {
      if (!spectralMirrorConfigured_ ||
          spectralMirrorRevision_ != renderer.waterSpectrumRevision()) {
        renderer::WaterMirrorSetSettings mirrorSettings{};
        mirrorSettings.maximumResolution = 128;
        mirrorSettings.samplesPerMinimumWavelength = 2.0f;
        mirrorSettings.inversionIterations = 3;
        renderer::WaterSpectralMirrorSet replacement;
        const double spectralTime = previousSimulationTime_ *
                                    renderer.waterSpectralControls().timeScale;
        if (!replacement.initialize(renderer.activeWaterCascades(),
                                    renderer.waterSpectralControls(),
                                    mirrorSettings) ||
            !replacement.update(spectralTime)) return false;
        spectralMirrors_ = std::move(replacement);
        spectralMirrorConfigured_ = true;
        spectralMirrorRevision_ = renderer.waterSpectrumRevision();
        __android_log_print(ANDROID_LOG_INFO, "Aether.Android",
            "[WaterPhysicsFFT] espelho ativo revisao=%llu cascatas=%u resolucao_max=%u sem readback.",
            static_cast<unsigned long long>(spectralMirrorRevision_),
            spectralMirrors_.cascadeCount(),spectralMirrors_.maximumResolution());
      }
      if (!spectralMirrors_.setControls(renderer.waterSpectralControls())) return false;
    }
    if (!physics_) {
      physics_ = AetherPhysics_CreateWorld({0,-9.81f,0}, 16);
      if (!physics_) return false;
      const auto &mesh=renderer.staticCollisionMesh();
      if (!mesh.empty()) {
        std::vector<AetherVec3> vertices;
        vertices.reserve(mesh.vertices.size());
        for(const auto &v:mesh.vertices) vertices.push_back({v.x,v.y,v.z});
        if(AetherPhysics_CreateStaticTriangleMesh(physics_,vertices.data(),static_cast<u32>(vertices.size()),
            mesh.indices.data(),static_cast<u32>(mesh.indices.size()),.5f)==AetherBodyHandle_Invalid) return false;
      }
      physics::WaterSimulationSettings settings;
      settings.water.forces.fluidDensity = 1400;
      if (!simulation_.configure(settings)) return false;
      for (u32 i=0;i<4;++i) {
        // A embarcação foi aumentada uniformemente 15x no asset cozido. O
        // proxy, a área de arrasto e a pegada das sondagens crescem juntos;
        // aumentar só a malha produziria um navio de 300 m boiando como bote.
        const float widths[4]={2,3,1.5f,4.4f*BoatScale};
        const float heights[4]={1.5f,1,2,2.4f*BoatScale};
        const float depths[4]={2,2,1.5f,16*BoatScale};
        extents_[i]={widths[i]*.5f,heights[i]*.5f,depths[i]*.5f};
        AetherBodyDesc desc{};
        desc.shape.kind=AetherShapeKind::Box; desc.shape.boxHalfExtent=extents_[i];
        desc.position={static_cast<float>(static_cast<int>(i)*5-5),2,-10};
        if(i==3) desc.position={0,2,BoatPositionZ};
        desc.rotation={0,0,0,1}; desc.motionType=AetherMotionType::Dynamic;
        bodies_[i]=AetherPhysics_CreateBody(physics_,&desc);
        // A wave-driven validation body must keep reacting to changing fluid
        // density. This sample opts out of sleep; global engine defaults stay.
        if(!AetherPhysics_SetAllowSleepingV2(physics_,bodies_[i],0)) return false;
        if (!simulation_.bind({bodies_[i],{physics::BuoyantShapeKind::Box,extents_[i]},widths[i]*depths[i]})) return false;
        if(i==3) AetherPhysics_SetLinearVelocity(physics_,bodies_[i],{0,0,8});
      }
    }
    if (!ripples_.isReady()) {
      renderer::WaterRippleSettings rippleSettings{};
      // Área modesta em volta dos corpos: ondulação de impacto só é legível de
      // perto, e área grande gasta resolução onde o espectro já entrega detalhe.
      rippleSettings.areaSize = 768.0f;
      rippleSettings.resolution = 256;
      rippleSettings.propagationSpeed = 8.0f;
      rippleSettings.damping = 0.45f;
      rippleSettings.maximumAmplitude = 4.0f;
      if (!ripples_.initialize(rippleSettings)) return false;
      ripples_.recenter(0.0f,BoatPositionZ);
    }
    auto setup=renderer.waterQuerySetup();
    setup.ripples=&ripples_;
    if (spectral) {
      setup.requested = renderer::WaterFieldProvider::SpectralCpu;
      setup.mirrorSet = &spectralMirrors_;
    }
    if (!water_.setVolume(1,setup)) return false;
    physics::WaterRuntimeSettings runtimeSettings;
    runtimeSettings.forces.fluidDensity=density;
    runtimeSettings.rippleGain=bodyRippleGain;
    if (!simulation_.setWaterSettings(runtimeSettings)) return false;
    const double delta=previous_<0?0:std::max(0.0,wallTime-previous_);
    previous_=wallTime;
    // O corpo que entra na água passa a levantar onda visível. Antes só o toque
    // do usuário gerava impulso, e um casco caindo do alto não deixava marca
    // nenhuma na superfície — a água ignorava quem flutuava nela.
    impactContext_={this,&renderer,
                    spectral ? renderer.waterSpectralControls().timeScale : 1.0f};
    physics::WaterSimulationHooks hooks{};
    hooks.context=&impactContext_;
    hooks.beforeStep=&OceanValidation::beforeStep;
    hooks.afterStep=&OceanValidation::onContact;
    const auto frame=simulation_.advance(physics_,water_,delta,1,paused,hooks,&ripples_);
    if (frame.error!=physics::WaterSimulationError::None) return false;
    for (u32 i=0;i<4;++i)
      if (!AetherPhysics_TryGetBodyPoseV2(physics_,bodies_[i],&poses_[i],&rotations_[i]))
        return false;
    // A ondulação avança com o mesmo relógio da física e é publicada para o
    // próximo quadro. Avançá-la depois do passo, e não antes, é o que faz o
    // deslocamento injetado pelos corpos deste passo aparecer neste passo.
    const double simulatedDelta = std::max(0.0, frame.simulationTime - previousSimulationTime_);
    previousSimulationTime_ = frame.simulationTime;
    if (!wakeEmitter_.configure(wakeSettings)) return false;
    if (!paused && simulatedDelta > 0.0) {
      const auto &p=poses_[3]; const auto &q=rotations_[3];
      const float forwardX=2.0f*(q.x*q.z+q.w*q.y);
      const float forwardZ=1.0f-2.0f*(q.x*q.x+q.y*q.y);
      const auto velocity=AetherPhysics_GetLinearVelocity(physics_,bodies_[3]);
      if (!wakeEmitter_.update({{p.x,p.z},{forwardX,forwardZ},{velocity.x,velocity.z},
          extents_[3].z,extents_[3].x,simulation_.submergedFraction(bodies_[3]),
          static_cast<float>(simulatedDelta)},ripples_)) return false;
    }
    if (!paused) ripples_.advance(static_cast<float>(simulatedDelta));
    if (spectral && !spectralMirrors_.update(
            frame.simulationTime * renderer.waterSpectralControls().timeScale)) return false;
    renderer.setWaterRipples(ripples_);
    renderTime=static_cast<float>(frame.simulationTime);
    for (u32 i=0;i<4;++i) {
      const AetherVec3 &p=poses_[i]; const AetherQuat &q=rotations_[i];
      const float x=q.x,y=q.y,z=q.z,w=q.w;
      float m[16]={1-2*(y*y+z*z),2*(x*y+z*w),2*(x*z-y*w),0,
                   2*(x*y-z*w),1-2*(x*x+z*z),2*(y*z+x*w),0,
                   2*(x*z+y*w),2*(y*z-x*w),1-2*(x*x+y*y),0,p.x,p.y,p.z,1};
      const float scale[3]={i==3?1:extents_[i].x*2,i==3?1:extents_[i].y*2,i==3?1:extents_[i].z*2};
      for(u32 c=0;c<3;++c) for(u32 r=0;r<3;++r) m[c*4+r]*=scale[c];
      const float center[3]={0,0,0};
      const auto &draws=renderer.mapDraws();
      for(u32 d=0;d<draws.size();++d) if(i<3 && draws[d].materialIndex==i+2)
        if(!renderer.queueMapDrawPose(d,m,center,.866026f)) return false;
      if(i==3) {
        if(boatDraws_.empty()) {
          for(u32 d=0;d<draws.size();++d) if(draws[d].materialIndex>=5) {
            BoatDraw binding{};
            binding.index=d;
            for(u32 axis=0;axis<3;++axis) binding.center[axis]=draws[d].boundsCenter[axis];
            binding.center[1]-=2; binding.center[2]-=BoatPositionZ;
            binding.radius=draws[d].boundsRadius;
            boatDraws_.push_back(binding);
          }
        }
        for(const auto &binding:boatDraws_)
          if(!renderer.queueMapDrawPose(binding.index,m,binding.center,binding.radius)) return false;
      }
    }
    if (spectral && frame.simulationTime >= nextTelemetrySimulationTime_) {
      __android_log_print(ANDROID_LOG_INFO, "Aether.Android",
          "[WaterPhysicsFFT] t=%.2f caixas_y=[%.3f,%.3f,%.3f] "
          "barco_y=%.3f barco_inclinacao_qxz=[%.3f,%.3f] esteira=%llu.",
          frame.simulationTime,
          static_cast<double>(poses_[0].y), static_cast<double>(poses_[1].y),
          static_cast<double>(poses_[2].y), static_cast<double>(poses_[3].y),
          static_cast<double>(rotations_[3].x), static_cast<double>(rotations_[3].z),
          static_cast<unsigned long long>(wakeEmitter_.emittedSections()));
      nextTelemetrySimulationTime_ = frame.simulationTime + 2.0;
    }
    return true;
  }
private:
  static constexpr float BoatScale=15.0f;
  static constexpr float BoatPositionZ=520.0f;
  AetherPhysicsWorld *physics_=nullptr;
  physics::WaterSimulation simulation_;
  renderer::WaterWorld water_;
  std::array<AetherBodyHandle,4> bodies_{};
  // Contexto do hook: ele é um ponteiro de função C, e precisa alcançar tanto
  // os corpos quanto o renderer que desenha o impulso.
  struct ImpactContext final {
    OceanValidation *owner = nullptr;
    InstancedRenderer *renderer = nullptr;
    float spectralTimeScale = 1.0f;
  };
  ImpactContext impactContext_{};

  static bool beforeStep(void *context, double simulationTime) {
    auto *impact = static_cast<ImpactContext *>(context);
    if (impact == nullptr || impact->owner == nullptr) return false;
    if (!impact->owner->spectralMirrorConfigured_) return true;
    return impact->owner->spectralMirrors_.update(
        simulationTime * impact->spectralTimeScale);
  }

  static void onContact(void *context, std::span<const physics::WaterContactEvent> events) {
    auto *impact = static_cast<ImpactContext *>(context);
    if (impact == nullptr || impact->owner == nullptr || impact->renderer == nullptr) return;
    for (const auto &event : events) {
      // Só a entrada. A saída de um corpo também mexe na água, mas com uma
      // fração da energia, e gastar um dos oito impulsos com ela deixaria menos
      // para os impactos que se veem.
      if (event.phase != physics::WaterContactPhase::Enter) continue;
      AetherVec3 position{}; AetherQuat rotation{};
      if (!AetherPhysics_TryGetBodyPoseV2(impact->owner->physics_, event.body, &position, &rotation))
        continue;
      const auto velocity = AetherPhysics_GetLinearVelocity(impact->owner->physics_, event.body);
      if (!std::isfinite(velocity.y) || velocity.y >= 0.0f) continue;

      renderer::WaterImpulse impulse{};
      impulse.center = {position.x, position.z};
      impulse.startTime = static_cast<float>(event.simulationTime);
      // A amplitude sai da velocidade de entrada: um corpo pousando de leve
      // ondula de leve. O teto existe porque a soma dos impulsos entra no
      // envelope de deslocamento que a visibilidade usa para cullar a água, e
      // estourá-lo faria a superfície sumir em vez de ondular mais.
      impulse.amplitude = std::min(-velocity.y * 0.08f, 0.35f);
      if (impulse.amplitude <= 0.01f) continue;
      const bool accepted = impact->renderer->addWaterImpulse(impulse);
      // O envelope de deslocamento que a visibilidade usa para cullar a água
      // pode recusar o impulso. Recusa silenciosa aqui viraria "a onda de
      // impacto não funciona" sem nenhuma pista de por quê.
      __android_log_print(ANDROID_LOG_INFO, "Aether.Android",
          "[WaterImpact] entrada v=%.2f m/s amplitude=%.3f em (%.1f,%.1f) %s.",
          static_cast<double>(velocity.y), static_cast<double>(impulse.amplitude),
          static_cast<double>(position.x), static_cast<double>(position.z),
          accepted ? "aceito" : "RECUSADO pelo envelope");
    }
  }

  renderer::WaterRippleField ripples_{};
  renderer::WaterWakeEmitter wakeEmitter_{};
  renderer::WaterSpectralMirrorSet spectralMirrors_{};
  bool spectralMirrorConfigured_ = false;
  u64 spectralMirrorRevision_ = 0;
  std::array<AetherVec3,4> extents_{};
  std::array<AetherVec3,4> poses_{};
  std::array<AetherQuat,4> rotations_{};
  struct BoatDraw { u32 index=0; float center[3]{}; float radius=0; };
  std::vector<BoatDraw> boatDraws_;
  double previous_=-1;
  double previousSimulationTime_=0;
  double nextTelemetrySimulationTime_=0;
};
}
