// Hidden OpenGL 4.5 compatibility context for HgiGL. No window is ever shown.
#pragma once
#include <stdexcept>
#include <string>

// No usable OpenGL context (Windows, Linux). The message is one line.
struct GlContextError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class HiddenGlContext {
public:
    HiddenGlContext();
    ~HiddenGlContext();
    HiddenGlContext(HiddenGlContext const &) = delete;
    HiddenGlContext &operator=(HiddenGlContext const &) = delete;
    void MakeCurrent();
    // Waits until the GPU has done everything submitted in this context, which must be current.
    void Finish();
    std::string Describe() const;

private:
#ifdef _WIN32
    void *_wnd = nullptr, *_dc = nullptr, *_rc = nullptr;
#elif !defined(__APPLE__)
    void *_display = nullptr, *_surface = nullptr, *_context = nullptr;
#endif
    [[maybe_unused]] unsigned _vao = 0;  // unused on macOS
};
