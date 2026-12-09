#pragma once

#include "core/base.h"

#include <vulkan/vulkan.h>

#include <vector>

// Janela de desktop para o renderer portátil (render/). Dois backends:
//  - Win32: janela nativa do Windows com VK_KHR_win32_surface;
//  - Headless: VK_EXT_headless_surface, sem tela. Usado pela bancada no Linux
//    (lavapipe) e na CI para exercitar o quadro inteiro sem monitor.
// Não há GLFW/SDL: a janela é pequena e a Astra já evita dependências de
// terceiros onde o próprio sistema resolve.

namespace ae::platform::desktop {

enum class WindowBackend : u32 { Win32, Headless };

struct DesktopInput {
  // Teclas de câmera livre (WASD + Q/E), botão direito arrastando para olhar.
  bool forward = false, back = false, left = false, right = false, up = false, down = false;
  bool fast = false;
  bool lookActive = false;
  float lookDeltaX = 0.0f, lookDeltaY = 0.0f; // pixels desde o último pump
  bool quitRequested = false;
};

class DesktopWindow final {
public:
  DesktopWindow() = default;
  ~DesktopWindow();
  DesktopWindow(const DesktopWindow &) = delete;
  DesktopWindow &operator=(const DesktopWindow &) = delete;

  static bool backendAvailable(WindowBackend backend);

  bool create(WindowBackend backend, u32 width, u32 height, const char *title);
  void destroy();

  // Processa a fila de eventos do sistema. Devolve false quando a janela fechou.
  bool pump();
  // Lê e zera o input acumulado desde a última chamada.
  DesktopInput takeInput();
  // Verdadeiro uma vez depois de cada mudança de tamanho.
  bool takeResized();
  bool minimized() const { return minimized_; }

  u32 width() const { return width_; }
  u32 height() const { return height_; }
  WindowBackend backend() const { return backend_; }

  // Extensões de instância que esta janela precisa.
  std::vector<const char *> instanceExtensions() const;
  VkSurfaceKHR createSurface(VkInstance instance) const;
  void setTitle(const char *title);

  // Uso interno do procedimento de janela do Win32.
  void onResize(u32 width, u32 height, bool minimized);
  void onKey(u32 key, bool down);
  void onMouseMove(i32 x, i32 y);
  void onRightButton(bool down, i32 x, i32 y);
  void onClose() { input_.quitRequested = true; open_ = false; }

private:
  WindowBackend backend_ = WindowBackend::Headless;
  void *nativeWindow_ = nullptr; // HWND no Win32
#if defined(_WIN32)
  void *nativeInstance_ = nullptr; // HINSTANCE
#endif
  u32 width_ = 0, height_ = 0;
  bool open_ = false;
  bool resized_ = false;
  bool minimized_ = false;
  DesktopInput input_{};
  i32 lastMouseX_ = 0, lastMouseY_ = 0;
};

} // namespace ae::platform::desktop
