#pragma once

// DxgiPresenter — present the OpenGL frame through a DXGI flip-model swap chain.
//
// Why: under NVIDIA's "Vulkan/OpenGL present method = Prefer layered on DXGI"
// (the driver default on recent drivers), a GL SwapBuffers can be composited
// while the frame is still being drawn whenever the GPU hits a periodic stall,
// so the window flashes the engine's start-of-frame clear (black). Measured
// 2026-11-30, see the project-present-flicker memory and Tools/present_probe.
//
// How: rendering stays 100% OpenGL. A small D3D11 device on the same GPU owns a
// swap chain on the game window. Irrlicht renders "the window" into a virtual
// back buffer FBO (Irrlicht patch #8 redirects framebuffer 0 to it). In
// endScene() the frame is blitted (Y-flipped) into a D3D11 texture shared via
// WGL_NV_DX_interop2. Unlocking that texture guarantees GL has FINISHED it, then
// it is copied to the back buffer and Present()ed. A frame cannot be shown half
// drawn on this path; that guarantee is what the layered driver path lacks.
//
// Any init failure (no interop extension, no D3D11, hybrid GPU mismatch) leaves
// the presenter inactive and the engine on plain GL SwapBuffers.

namespace irr { namespace video { class IVideoDriver; } }

class DxgiPresenter
{
public:
    DxgiPresenter() = default;
    ~DxgiPresenter();
    DxgiPresenter(const DxgiPresenter&) = delete;
    DxgiPresenter& operator=(const DxgiPresenter&) = delete;

    // Requires the GL context current on the window's DC. On success Irrlicht's
    // window framebuffer is redirected and endScene() presents through DXGI.
    bool init(irr::video::IVideoDriver* driver, void* hwnd, unsigned width, unsigned height, bool vsync);

    // Restores plain GL presentation. Safe to call when inactive.
    void shutdown();

    // Call once per frame before beginScene(): follows window resizes.
    void beginFrame(unsigned width, unsigned height);

    // Diagnostic: save the swap chain back buffer, exactly as handed to Present(),
    // as a top-down 32-bit BMP on the given presented frame (1-based).
    void requestDump(const char* path, unsigned atFrame);

    bool     active() const      { return m_active; }
    // The FBO that currently stands for "the window" (0 when inactive).
    unsigned windowFbo() const   { return m_active ? m_vbbFbo : 0u; }

private:
    static bool presentHook(void* self);
    bool present();
    bool createSized(unsigned w, unsigned h);
    void destroySized();
    void fallBackToGL(const char* why, long hr);

    irr::video::IVideoDriver* m_driver = nullptr;
    void*    m_hwnd      = nullptr;
    bool     m_active    = false;
    bool     m_vsync     = true;
    bool     m_tearing   = false;   // DXGI_FEATURE_PRESENT_ALLOW_TEARING
    unsigned m_swapFlags = 0;
    unsigned m_w = 0, m_h = 0;
    unsigned m_frame = 0, m_dumpAt = 0;
    char     m_dumpPath[260] = {};
    void     dumpBackBuffer();

    // D3D11 / DXGI (opaque here to keep windows.h and d3d11.h out of the header)
    void* m_d3d       = nullptr;   // ID3D11Device*
    void* m_d3dCtx    = nullptr;   // ID3D11DeviceContext*
    void* m_swap      = nullptr;   // IDXGISwapChain1*
    void* m_sharedTex = nullptr;   // ID3D11Texture2D* registered with GL
    void* m_backBuf   = nullptr;   // ID3D11Texture2D* swap chain buffer 0

    // WGL_NV_DX_interop2
    void* m_ixDev = nullptr;       // HANDLE from wglDXOpenDeviceNV
    void* m_ixObj = nullptr;       // HANDLE for m_sharedTex

    // GL objects
    unsigned m_ixRb = 0, m_ixFbo = 0;                       // the shared texture as an FBO
    unsigned m_vbbFbo = 0, m_vbbColor = 0, m_vbbDepth = 0;  // the virtual back buffer
};
