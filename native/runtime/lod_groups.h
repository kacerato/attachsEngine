#pragma once
// Seleção dos LOD Groups para uma vista: o que some e o que cruza.
//
// Roda na CPU, uma vez por vista, como o LODGroup da Unity: é barata (um
// componente por grupo, não um por desenho) e o resultado só muda quando a
// câmera cruza uma faixa ou uma animação de troca está correndo. Quem desenha
// usa o resultado para marcar desenhos invisíveis e para escrever a cobertura
// do cross-fade — a topologia não muda, então a publicação é a de poses.
#include "runtime/scene_components.h"
#include "core/scratch_vector.h"
#include "runtime/transform_math.h"
#include "scene/lod_group.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ae::runtime {

struct LodView {
  float position[3]{};
  float verticalFov = 1.0471976f;
  // Positivo: projeção ortográfica com esta meia altura.
  float orthographicHalfHeight = 0;
};

// Altura relativa do grupo `id` nesta vista e o nível que ela escolhe
// (`levelCount` = Culled). Falso quando o objeto não tem um LOD Group válido.
// É a mesma conta da seleção e da linha "Na vista" do Inspector.
inline bool lodGroupViewLevel(const SceneGraph &graph, ObjectId id, const LodView &view, float &relative, u32 &level) {
  const auto *object = graph.find(id);
  const auto *group = object ? static_cast<const scene::LodGroup *>(object->components.find(scene::LodGroup::descriptor)) : nullptr;
  float world[16];
  if (!group || !group->enabled || !group->valid() || !worldMatrix(graph, id, world)) return false;
  float scale = 0;
  for (u32 column = 0; column < 3; ++column)
    scale = std::max(scale, std::sqrt(world[column * 4] * world[column * 4] + world[column * 4 + 1] * world[column * 4 + 1] +
                                      world[column * 4 + 2] * world[column * 4 + 2]));
  const float dx = world[12] - view.position[0], dy = world[13] - view.position[1], dz = world[14] - view.position[2];
  relative = scene::lodRelativeHeight(group->size * scale, std::sqrt(dx * dx + dy * dy + dz * dz), view.verticalFov,
                                      view.orthographicHalfHeight);
  level = scene::selectLodGroupLevel(*group, relative);
  return true;
}

// Estado de EXECUÇÃO do Animate Cross-fading: por grupo, o nível que estava na
// tela, o que está entrando e quando a troca começou. Nunca é gravado.
struct LodCrossFadeClock {
  struct Transition { u32 from = 0, to = 0; double start = 0; bool known = false; };
  std::unordered_map<ObjectId, Transition> groups;
};

// O que a vista faz com um objeto de nível. `hidden` some; senão `dither` é a
// cobertura com sinal do contrato do renderer (renderer/lod_selection.h e o
// shader lod_dither.glsl): positivo no nível que sai, negativo no que entra,
// complementares; zero é o objeto inteiro.
struct LodObjectState {
  ObjectId object = kInvalidObject;
  bool hidden = false;
  float dither = 0;
  bool operator==(const LodObjectState &o) const {
    return object == o.object && hidden == o.hidden && dither == o.dither;
  }
};

// Estados ordenados por objeto; só aparecem os objetos que algum grupo afeta.
// Um nível sem objeto, com referência inválida (fora da hierarquia do grupo)
// ou um grupo inativo não escondem nada. Um objeto comum a dois níveis fica
// com o estado mais visível entre eles. `clock` é opcional: sem ele, a troca
// animada é direta.
//
// Roda a cada quadro publicado (editor e Play): preenche `out` reaproveitando a
// capacidade. As contribuições vão para um vetor ordenado por (objeto, ordem de
// chegada) em vez de um mapa de hash, que alocava um nó por objeto de LOD em
// todo quadro; a regra de mescla é a mesma, aplicada na mesma ordem.
inline void lodObjectStates(const SceneGraph &graph, const LodView &view, LodCrossFadeClock *clock, double now,
                            std::vector<LodObjectState> &out) {
  struct Contribution {
    ObjectId object;
    u32 order;
    bool hidden;
    float dither;
  };
  ScratchVector<ObjectId> idsScratch;
  auto &ids = *idsScratch;
  graph.collectSubtree(graph.root(), ids);
  ScratchVector<Contribution> contributionsScratch;
  auto &contributions = *contributionsScratch;
  ScratchVector<ObjectId> aliveScratch;
  auto &alive = *aliveScratch;
  const auto merge = [&](ObjectId member, bool hidden, float dither) {
    contributions.push_back({member, static_cast<u32>(contributions.size()), hidden, dither});
  };
  for (const auto id : ids) {
    const auto *object = graph.find(id);
    if (!object || !graph.activeInHierarchy(id)) continue;
    const auto *group = static_cast<const scene::LodGroup *>(object->components.find(scene::LodGroup::descriptor));
    float relative = 0;
    u32 chosen = 0;
    if (!group || !lodGroupViewLevel(graph, id, view, relative, chosen)) continue;
    alive.push_back(id);
    // Par que está na tela: `shown` inteiro ou saindo, `next` entrando.
    u32 shown = chosen, next = group->levelCount;
    float factor = 0;
    if (group->fadeMode == scene::LodFadeMode::CrossFade && group->animateCrossFading && !group->forcedLevel && clock) {
      auto &transition = clock->groups[id];
      // Primeira vista do grupo: já parado no nível escolhido, sem animar a entrada.
      if (!transition.known) transition = {chosen, chosen, now - scene::LodCrossFadeAnimationSeconds, true};
      if (transition.to != chosen) {
        // Troca no meio de outra: parte do que está mais visível agora.
        const float progress = static_cast<float>((now - transition.start) / scene::LodCrossFadeAnimationSeconds);
        transition = {progress < .5f ? transition.from : transition.to, chosen, now, true};
      }
      factor = std::clamp(static_cast<float>((now - transition.start) / scene::LodCrossFadeAnimationSeconds), 0.0f, 1.0f);
      if (factor < 1 && transition.from != transition.to) {
        shown = transition.from;
        next = transition.to;
      } else {
        factor = 0;
      }
    } else {
      if (clock) clock->groups.erase(id);
      factor = scene::lodGroupFadeFactor(*group, chosen, relative);
      if (factor > 0) next = chosen + 1; // `levelCount` quando o último some aos poucos
    }
    for (u32 level = 0; level < group->levelCount; ++level) {
      const auto root = group->levels[level];
      if (!root || !referenceAccepts(graph, id, scene::lodGroupReferences[level], root, true)) continue;
      ScratchVector<ObjectId> subtreeScratch;
      auto &subtree = *subtreeScratch;
      graph.collectSubtree(static_cast<ObjectId>(root), subtree);
      const bool isShown = level == shown && shown < group->levelCount;
      const bool isNext = factor > 0 && level == next;
      // O que sai ainda aparece em (1 - factor); o que entra em factor.
      const float dither = isShown ? (factor > 0 ? factor : 0) : isNext ? -factor : 0;
      for (const auto member : subtree) merge(member, !(isShown || isNext), dither);
    }
  }
  if (clock) {
    std::sort(alive.begin(), alive.end());
    for (auto it = clock->groups.begin(); it != clock->groups.end();)
      it = std::binary_search(alive.begin(), alive.end(), it->first) ? std::next(it) : clock->groups.erase(it);
  }
  // Ordem de chegada dentro do objeto preservada: o resultado é o mesmo do
  // try_emplace + mescla anterior. std::sort, não stable_sort (que aloca).
  std::sort(contributions.begin(), contributions.end(), [](const Contribution &a, const Contribution &b) {
    return a.object != b.object ? a.object < b.object : a.order < b.order;
  });
  out.clear();
  for (const auto &c : contributions) {
    if (out.empty() || out.back().object != c.object) {
      out.push_back(LodObjectState{c.object, c.hidden, c.hidden ? 0 : c.dither});
      continue;
    }
    // Mais visível vence: inteiro > com cobertura > escondido.
    auto &current = out.back();
    if (c.hidden) continue;
    if (current.hidden || c.dither == 0 || (current.dither != 0 && std::abs(c.dither) < std::abs(current.dither))) {
      current.hidden = false;
      current.dither = c.dither;
    }
  }
}

inline std::vector<LodObjectState> lodObjectStates(const SceneGraph &graph, const LodView &view,
                                                   LodCrossFadeClock *clock = nullptr, double now = 0) {
  std::vector<LodObjectState> result;
  lodObjectStates(graph, view, clock, now, result);
  return result;
}

// Verdadeiro enquanto alguma troca animada ainda está correndo: a tela precisa
// ser republicada a cada quadro até ela terminar.
inline bool lodCrossFadeRunning(const LodCrossFadeClock &clock, double now) {
  for (const auto &[id, transition] : clock.groups)
    if (transition.from != transition.to && now - transition.start < scene::LodCrossFadeAnimationSeconds) return true;
  return false;
}

// Objetos escondidos, ordenados — a seleção sem cross-fade.
inline std::vector<ObjectId> lodHiddenObjects(const SceneGraph &graph, const LodView &view) {
  std::vector<ObjectId> hidden;
  for (const auto &state : lodObjectStates(graph, view))
    if (state.hidden) hidden.push_back(state.object);
  return hidden;
}

} // namespace ae::runtime
