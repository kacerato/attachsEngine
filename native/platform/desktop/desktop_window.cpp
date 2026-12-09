#include "platform/desktop/desktop_window.h"

#include "platform/log.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <vulkan/vulkan_win32.h>
#endif

namespace ae::platform::desktop {
namespace {
constexpr const char *LogTag = "Astra.Desktop";

#if defined(_WIN32)
constexpr const wchar_t *WindowClassName = L"AstraDesktopWindow";

LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
  auto *self = reinterpret_cast<DesktopWindow *>(GetWindowLongPtrW(window, GWLP_USERDATA));
  if (message == WM_NCCREATE) {
    const auto *create = reinterpret_cast<const CREATESTRUCTW *>(lParam);
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    return DefWindowProcW(window, message, wParam, lParam);
  }
  if (self == nullptr) return DefWindowProcW(window, message, wParam, lParam);
  switch (message) {
  case WM_CLOSE:
    self->onClose();
    return 0;
  case WM_SIZE:
    self->onResize(LOWORD(lParam), HIWORD(lParam), wParam == SIZE_MINIMIZED);
    return 0;
  case WM_KEYDOWN:
  case WM_SYSKEYDOWN:
    self->onKey(static_cast<u32>(wParam), true);
    return 0;
  case WM_KEYUP:
  case WM_SYSKEYUP:
    self->onKey(static_cast<u32>(wParam), false);
    return 0;
  case WM_MOUSEMOVE:
    self->onMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
    return 0;
  case WM_RBUTTONDOWN:
    SetCapture(window);
    self->onRightButton(true, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
    return 0;
  case WM_RBUTTONUP:
    ReleaseCapture();
    self->onRightButton(false, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
    return 0;
  case WM_ERASEBKGND:
    return 1; // o Vulkan pinta a área inteira
  default:
    return DefWindowProcW(window, message, wParam, lParam);
  }
}
#endif
} // namespace

DesktopWindow::~DesktopWindow() { destroy(); }

bool DesktopWindow::backendAvailable(WindowBackend backend) {
#if defined(_WIN32)
  (void)backend;
  return true;
#else
  return backend == WindowBackend::Headless;
#endif
}

bool DesktopWindow::create(WindowBackend backend, u32 width, u32 height, const char *title) {
  destroy();
  if (!backendAvailable(backend) || width == 0 || height == 0) return false;
  backend_ = backend;
  width_ = width;
  height_ = height;
  if (backend == WindowBackend::Headless) {
    open_ = true;
    return true;
  }
#if defined(_WIN32)
  // Por monitor: o tamanho pedido é em pixels físicos, não em pontos escalados.
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  HINSTANCE instance = GetModuleHandleW(nullptr);
  WNDCLASSEXW windowClass{};
  windowClass.cbSize = sizeof(windowClass);
  windowClass.style = CS_HREDRAW | CS_VREDRAW;
  windowClass.lpfnWndProc = windowProcedure;
  windowClass.hInstance = instance;
  windowClass.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
  windowClass.lpszClassName = WindowClassName;
  RegisterClassExW(&windowClass); // falha inofensiva se já registrada
  RECT rect{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
  const DWORD style = WS_OVERLAPPEDWINDOW;
  AdjustWindowRect(&rect, style, FALSE);
  wchar_t wideTitle[256]{};
  MultiByteToWideChar(CP_UTF8, 0, title != nullptr ? title : "Astra", -1, wideTitle, 255);
  HWND window = CreateWindowExW(0, WindowClassName, wideTitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
                                rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                                instance, this);
  if (window == nullptr) {
    logPrint(LogLevel::Error, LogTag, "CreateWindowExW falhou (%lu).", GetLastError());
    return false;
  }
  ShowWindow(window, SW_SHOW);
  nativeWindow_ = window;
  nativeInstance_ = instance;
  open_ = true;
  RECT client{};
  GetClientRect(window, &client);
  width_ = static_cast<u32>(client.right - client.left);
  height_ = static_cast<u32>(client.bottom - client.top);
  return true;
#else
  (void)title;
  return false;
#endif
}

void DesktopWindow::destroy() {
#if defined(_WIN32)
  if (nativeWindow_ != nullptr) DestroyWindow(static_cast<HWND>(nativeWindow_));
#endif
  nativeWindow_ = nullptr;
  open_ = false;
}

bool DesktopWindow::pump() {
#if defined(_WIN32)
  if (backend_ == WindowBackend::Win32) {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      if (message.message == WM_QUIT) open_ = false;
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
  }
#endif
  return open_;
}

DesktopInput DesktopWindow::takeInput() {
  DesktopInput result = input_;
  input_.lookDeltaX = 0.0f;
  input_.lookDeltaY = 0.0f;
  input_.quitRequested = false;
  return result;
}

bool DesktopWindow::takeResized() {
  const bool result = resized_;
  resized_ = false;
  return result;
}

void DesktopWindow::onResize(u32 width, u32 height, bool minimized) {
  minimized_ = minimized || width == 0 || height == 0;
  if (minimized_) return;
  if (width != width_ || height != height_) resized_ = true;
  width_ = width;
  height_ = height;
}

void DesktopWindow::onKey(u32 key, bool down) {
  switch (key) {
  case 'W': input_.forward = down; break;
  case 'S': input_.back = down; break;
  case 'A': input_.left = down; break;
  case 'D': input_.right = down; break;
  case 'E': input_.up = down; break;
  case 'Q': input_.down = down; break;
  case 0x10: input_.fast = down; break; // VK_SHIFT
  case 0x1B: if (down) input_.quitRequested = true; break; // VK_ESCAPE
  default: break;
  }
}

void DesktopWindow::onMouseMove(i32 x, i32 y) {
  if (input_.lookActive) {
    input_.lookDeltaX += static_cast<float>(x - lastMouseX_);
    input_.lookDeltaY += static_cast<float>(y - lastMouseY_);
  }
  lastMouseX_ = x;
  lastMouseY_ = y;
}

void DesktopWindow::onRightButton(bool down, i32 x, i32 y) {
  input_.lookActive = down;
  lastMouseX_ = x;
  lastMouseY_ = y;
}

std::vector<const char *> DesktopWindow::instanceExtensions() const {
  std::vector<const char *> extensions{VK_KHR_SURFACE_EXTENSION_NAME};
  if (backend_ == WindowBackend::Headless) extensions.push_back("VK_EXT_headless_surface");
#if defined(_WIN32)
  if (backend_ == WindowBackend::Win32) extensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
#endif
  return extensions;
}

VkSurfaceKHR DesktopWindow::createSurface(VkInstance instance) const {
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  if (backend_ == WindowBackend::Headless) {
    // Estrutura de VK_EXT_headless_surface declarada à mão: o cabeçalho existe
    // em todos os SDKs recentes, mas o renderer compila também com os headers
    // do NDK, onde a extensão não aparece.
    struct HeadlessSurfaceCreateInfo {
      VkStructureType sType;
      const void *pNext;
      VkFlags flags;
    } info{static_cast<VkStructureType>(1000256000), nullptr, 0};
    using CreateHeadless = VkResult(VKAPI_PTR *)(VkInstance, const HeadlessSurfaceCreateInfo *,
                                                 const VkAllocationCallbacks *, VkSurfaceKHR *);
    auto create = reinterpret_cast<CreateHeadless>(
        vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT"));
    if (create == nullptr || create(instance, &info, nullptr, &surface) != VK_SUCCESS) {
      logPrint(LogLevel::Error, LogTag, "vkCreateHeadlessSurfaceEXT indisponível ou falhou.");
      return VK_NULL_HANDLE;
    }
    return surface;
  }
#if defined(_WIN32)
  VkWin32SurfaceCreateInfoKHR info{};
  info.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
  info.hinstance = static_cast<HINSTANCE>(nativeInstance_);
  info.hwnd = static_cast<HWND>(nativeWindow_);
  if (vkCreateWin32SurfaceKHR(instance, &info, nullptr, &surface) != VK_SUCCESS) {
    logPrint(LogLevel::Error, LogTag, "vkCreateWin32SurfaceKHR falhou.");
    return VK_NULL_HANDLE;
  }
#else
  (void)instance;
#endif
  return surface;
}

void DesktopWindow::setTitle(const char *title) {
#if defined(_WIN32)
  if (nativeWindow_ == nullptr || title == nullptr) return;
  wchar_t wideTitle[256]{};
  MultiByteToWideChar(CP_UTF8, 0, title, -1, wideTitle, 255);
  SetWindowTextW(static_cast<HWND>(nativeWindow_), wideTitle);
#else
  (void)title;
#endif
}

} // namespace ae::platform::desktop
