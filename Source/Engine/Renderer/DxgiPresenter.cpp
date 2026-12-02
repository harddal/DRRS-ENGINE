#include "Engine/Renderer/DxgiPresenter.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <GL/gl.h>
#undef max
#undef min

#include <cstdio>
#include <cstring>
#include <spdlog/spdlog.h>

#include "IVideoDriver.h"
#include "IOpenGLPresentHook.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

// Port of the measured prototype in Tools/present_probe/gl_control.cpp (mode 1:
// swap chain on the GL window). 2026-11-30 A/B under load: GL SwapBuffers showed
// 6 half-drawn frames per 80 s, this path 0.

namespace
{
    // GL 3.0 FBO entry points + WGL_NV_DX_interop2, resolved at init (context current).
    typedef void   (__stdcall* PFN_GenObjs)(GLsizei, GLuint*);
    typedef void   (__stdcall* PFN_DelObjs)(GLsizei, const GLuint*);
    typedef void   (__stdcall* PFN_Bind)(GLenum, GLuint);
    typedef void   (__stdcall* PFN_FbRb)(GLenum, GLenum, GLenum, GLuint);
    typedef GLenum (__stdcall* PFN_CheckFb)(GLenum);
    typedef void   (__stdcall* PFN_RbStorage)(GLenum, GLenum, GLsizei, GLsizei);
    typedef void   (__stdcall* PFN_Blit)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    typedef HANDLE (WINAPI* PFN_DXOpen)(void*);
    typedef BOOL   (WINAPI* PFN_DXClose)(HANDLE);
    typedef HANDLE (WINAPI* PFN_DXReg)(HANDLE, void*, GLuint, GLenum, GLenum);
    typedef BOOL   (WINAPI* PFN_DXUnreg)(HANDLE, HANDLE);
    typedef BOOL   (WINAPI* PFN_DXLock)(HANDLE, GLint, HANDLE*);
    typedef const char* (WINAPI* PFN_WglExtStr)(HDC);

    PFN_GenObjs   glGenFramebuffers_ = nullptr, glGenRenderbuffers_ = nullptr;
    PFN_DelObjs   glDeleteFramebuffers_ = nullptr, glDeleteRenderbuffers_ = nullptr;
    PFN_Bind      glBindFramebuffer_ = nullptr, glBindRenderbuffer_ = nullptr;
    PFN_FbRb      glFramebufferRenderbuffer_ = nullptr;
    PFN_CheckFb   glCheckFramebufferStatus_ = nullptr;
    PFN_RbStorage glRenderbufferStorage_ = nullptr;
    PFN_Blit      glBlitFramebuffer_ = nullptr;
    PFN_DXOpen    wglDXOpenDeviceNV_ = nullptr;
    PFN_DXClose   wglDXCloseDeviceNV_ = nullptr;
    PFN_DXReg     wglDXRegisterObjectNV_ = nullptr;
    PFN_DXUnreg   wglDXUnregisterObjectNV_ = nullptr;
    PFN_DXLock    wglDXLockObjectsNV_ = nullptr, wglDXUnlockObjectsNV_ = nullptr;

    constexpr GLenum kFramebuffer       = 0x8D40;
    constexpr GLenum kReadFramebuffer   = 0x8CA8;
    constexpr GLenum kDrawFramebuffer   = 0x8CA9;
    constexpr GLenum kRenderbuffer      = 0x8D41;
    constexpr GLenum kColorAttachment0  = 0x8CE0;
    constexpr GLenum kDepthAttachment   = 0x8D00;
    constexpr GLenum kFramebufferComplete = 0x8CD5;
    constexpr GLenum kRGBA8             = 0x8058;
    // MUST equal the scene RTT's depth format (Irrlicht FBO depth texture with
    // ZBufferBits = 32): RenderManager blits scene depth into the window, and an
    // FBO-to-FBO depth blit with mismatched formats is GL_INVALID_OPERATION.
    constexpr GLenum kDepth32           = 0x81A7;   // GL_DEPTH_COMPONENT32
    constexpr GLenum kFramebufferSRGB   = 0x8DB9;
    constexpr GLenum kAccessWriteDiscard = 0x0002;  // WGL_ACCESS_WRITE_DISCARD_NV

    template <class T> void rel(void*& p) { if (p) { static_cast<T*>(p)->Release(); p = nullptr; } }

    template <class F> bool load(F& fn, const char* name)
    {
        fn = reinterpret_cast<F>(::wglGetProcAddress(name));
        if (!fn) spdlog::warn("DxgiPresenter: {} not available", name);
        return fn != nullptr;
    }
}

DxgiPresenter::~DxgiPresenter()
{
    shutdown();
}

bool DxgiPresenter::init(irr::video::IVideoDriver* driver, void* hwnd, unsigned width, unsigned height, bool vsync)
{
    shutdown();
    m_driver = driver;
    m_hwnd   = hwnd;
    m_vsync  = vsync;

    auto fail = [this](const char* what, long hr) {
        spdlog::warn("DxgiPresenter: {} failed (hr=0x{:08x}) — staying on GL SwapBuffers", what, static_cast<unsigned long>(hr));
        shutdown();
        return false;
    };

    if (!driver || !hwnd || !::wglGetCurrentContext())
        return fail("precondition (driver/window/current GL context)", 0);

    // The extension string is the authoritative check; the entry points alone can
    // resolve on drivers that then refuse every call.
    PFN_WglExtStr wglGetExtensionsStringARB_ = nullptr;
    load(wglGetExtensionsStringARB_, "wglGetExtensionsStringARB");
    const char* wglExt = wglGetExtensionsStringARB_ ? wglGetExtensionsStringARB_(::wglGetCurrentDC()) : nullptr;
    if (!wglExt || !std::strstr(wglExt, "WGL_NV_DX_interop2"))
        return fail("WGL_NV_DX_interop2 not exposed", 0);

    bool ok = true;
    ok &= load(glGenFramebuffers_, "glGenFramebuffers");
    ok &= load(glDeleteFramebuffers_, "glDeleteFramebuffers");
    ok &= load(glBindFramebuffer_, "glBindFramebuffer");
    ok &= load(glFramebufferRenderbuffer_, "glFramebufferRenderbuffer");
    ok &= load(glCheckFramebufferStatus_, "glCheckFramebufferStatus");
    ok &= load(glGenRenderbuffers_, "glGenRenderbuffers");
    ok &= load(glDeleteRenderbuffers_, "glDeleteRenderbuffers");
    ok &= load(glBindRenderbuffer_, "glBindRenderbuffer");
    ok &= load(glRenderbufferStorage_, "glRenderbufferStorage");
    ok &= load(glBlitFramebuffer_, "glBlitFramebuffer");
    ok &= load(wglDXOpenDeviceNV_, "wglDXOpenDeviceNV");
    ok &= load(wglDXCloseDeviceNV_, "wglDXCloseDeviceNV");
    ok &= load(wglDXRegisterObjectNV_, "wglDXRegisterObjectNV");
    ok &= load(wglDXUnregisterObjectNV_, "wglDXUnregisterObjectNV");
    ok &= load(wglDXLockObjectsNV_, "wglDXLockObjectsNV");
    ok &= load(wglDXUnlockObjectsNV_, "wglDXUnlockObjectsNV");
    if (!ok)
        return fail("GL/WGL entry point lookup", 0);

    // D3D11 must live on the GPU that runs the GL context (hybrid systems have
    // two). GL exposes no adapter LUID here, so match the PCI vendor and prefer
    // the adapter driving the window's monitor.
    const char* vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
    const UINT wantVendor = !vendor ? 0
        : std::strstr(vendor, "NVIDIA") ? 0x10DE
        : (std::strstr(vendor, "ATI") || std::strstr(vendor, "AMD")) ? 0x1002
        : std::strstr(vendor, "Intel") ? 0x8086 : 0;

    IDXGIFactory2* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
    if (FAILED(hr))
        return fail("CreateDXGIFactory1", hr);

    const HMONITOR mon = ::MonitorFromWindow(static_cast<HWND>(hwnd), MONITOR_DEFAULTTONEAREST);
    IDXGIAdapter1* chosen = nullptr;
    bool chosenOnMonitor = false;
    IDXGIAdapter1* ad = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        DXGI_ADAPTER_DESC1 d{};
        ad->GetDesc1(&d);
        if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || d.VendorId != wantVendor)
        {
            ad->Release();
            continue;
        }
        bool onMonitor = false;
        IDXGIOutput* out = nullptr;
        for (UINT k = 0; ad->EnumOutputs(k, &out) != DXGI_ERROR_NOT_FOUND; ++k)
        {
            DXGI_OUTPUT_DESC od{};
            out->GetDesc(&od);
            onMonitor |= (od.Monitor == mon);
            out->Release();
        }
        if (!chosen || (onMonitor && !chosenOnMonitor))
        {
            if (chosen) chosen->Release();
            chosen = ad;
            chosenOnMonitor = onMonitor;
        }
        else
            ad->Release();
    }
    if (!chosen)
    {
        factory->Release();
        return fail("no DXGI adapter matches the GL vendor", 0);
    }
    {
        DXGI_ADAPTER_DESC1 d{};
        chosen->GetDesc1(&d);
        char name[128] = {};
        ::WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
        spdlog::info("DxgiPresenter: D3D11 adapter '{}' (GL vendor '{}')", name, vendor ? vendor : "?");
    }

    ID3D11Device* d3d = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    hr = D3D11CreateDevice(chosen, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                           D3D11_SDK_VERSION, &d3d, nullptr, &ctx);
    chosen->Release();
    if (FAILED(hr))
    {
        factory->Release();
        return fail("D3D11CreateDevice", hr);
    }
    m_d3d = d3d;
    m_d3dCtx = ctx;

    // Tearing (vsync off without a blocking Present) needs DXGI 1.5 + OS support.
    {
        IDXGIFactory5* f5 = nullptr;
        if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&f5))))
        {
            BOOL allow = FALSE;
            if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
                m_tearing = allow == TRUE;
            f5->Release();
        }
    }
    m_swapFlags = m_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

    m_w = width  ? width  : 1;
    m_h = height ? height : 1;
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = m_w;
    sd.Height = m_h;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = m_swapFlags;
    IDXGISwapChain1* swap = nullptr;
    hr = factory->CreateSwapChainForHwnd(d3d, static_cast<HWND>(hwnd), &sd, nullptr, nullptr, &swap);
    if (FAILED(hr))
    {   // Windows 8.x has no FLIP_DISCARD (and no tearing).
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        sd.Flags = m_swapFlags = 0;
        m_tearing = false;
        hr = factory->CreateSwapChainForHwnd(d3d, static_cast<HWND>(hwnd), &sd, nullptr, nullptr, &swap);
    }
    if (FAILED(hr))
    {
        factory->Release();
        return fail("CreateSwapChainForHwnd", hr);
    }
    m_swap = swap;
    // Irrlicht owns window mode changes; DXGI must not react to Alt+Enter.
    factory->MakeWindowAssociation(static_cast<HWND>(hwnd), DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    factory->Release();

    // One queued frame: the same input latency a vsynced GL swap gives.
    {
        IDXGIDevice1* dxgiDev = nullptr;
        if (SUCCEEDED(d3d->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDev))))
        {
            dxgiDev->SetMaximumFrameLatency(1);
            dxgiDev->Release();
        }
    }

    m_ixDev = wglDXOpenDeviceNV_(d3d);
    if (!m_ixDev)
        return fail("wglDXOpenDeviceNV", static_cast<long>(::GetLastError()));

    glGenRenderbuffers_(1, &m_ixRb);
    glGenFramebuffers_(1, &m_ixFbo);
    glGenRenderbuffers_(1, &m_vbbColor);
    glGenRenderbuffers_(1, &m_vbbDepth);
    glGenFramebuffers_(1, &m_vbbFbo);
    if (!createSized(m_w, m_h))
        return fail("interop/virtual back buffer setup", 0);

    // Hand "the window" to the virtual back buffer and take over endScene().
    if (!irr::video::setOpenGLWindowFramebuffer(driver, m_vbbFbo) ||
        !irr::video::setOpenGLPresentHook(driver, &DxgiPresenter::presentHook, this))
        return fail("Irrlicht present hook (patch #8 missing from Irrlicht.lib?)", 0);

    m_active = true;
    spdlog::info("DxgiPresenter: active — {}x{} {} x2, vsync {}, tearing {}",
                 m_w, m_h, sd.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ? "FLIP_DISCARD" : "FLIP_SEQUENTIAL",
                 m_vsync ? "on" : "off", m_tearing ? "supported" : "unsupported");
    return true;
}

bool DxgiPresenter::createSized(unsigned w, unsigned h)
{
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(static_cast<ID3D11Device*>(m_d3d)->CreateTexture2D(&td, nullptr, &tex)))
        return false;
    m_sharedTex = tex;

    ID3D11Texture2D* back = nullptr;
    if (FAILED(static_cast<IDXGISwapChain1*>(m_swap)->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))))
        return false;
    m_backBuf = back;   // flip model: buffer 0 always aliases the current back buffer

    m_ixObj = wglDXRegisterObjectNV_(m_ixDev, tex, m_ixRb, kRenderbuffer, kAccessWriteDiscard);
    if (!m_ixObj)
    {
        spdlog::warn("DxgiPresenter: wglDXRegisterObjectNV failed (GLE {})", static_cast<unsigned long>(::GetLastError()));
        return false;
    }

    GLint prevFb = 0;
    glGetIntegerv(0x8CA6 /*GL_FRAMEBUFFER_BINDING*/, &prevFb);

    // An interop renderbuffer is only valid GL storage while LOCKED: attaching or
    // checking it unlocked reports GL_FRAMEBUFFER_UNSUPPORTED (0x8CDD).
    HANDLE obj = m_ixObj;
    wglDXLockObjectsNV_(m_ixDev, 1, &obj);
    glBindFramebuffer_(kFramebuffer, m_ixFbo);
    glFramebufferRenderbuffer_(kFramebuffer, kColorAttachment0, kRenderbuffer, m_ixRb);
    const GLenum ixStatus = glCheckFramebufferStatus_(kFramebuffer);
    wglDXUnlockObjectsNV_(m_ixDev, 1, &obj);

    glBindRenderbuffer_(kRenderbuffer, m_vbbColor);
    glRenderbufferStorage_(kRenderbuffer, kRGBA8, (GLsizei)w, (GLsizei)h);
    glBindRenderbuffer_(kRenderbuffer, m_vbbDepth);
    glRenderbufferStorage_(kRenderbuffer, kDepth32, (GLsizei)w, (GLsizei)h);
    glBindRenderbuffer_(kRenderbuffer, 0);
    glBindFramebuffer_(kFramebuffer, m_vbbFbo);
    glFramebufferRenderbuffer_(kFramebuffer, kColorAttachment0, kRenderbuffer, m_vbbColor);
    glFramebufferRenderbuffer_(kFramebuffer, kDepthAttachment, kRenderbuffer, m_vbbDepth);
    const GLenum vbbStatus = glCheckFramebufferStatus_(kFramebuffer);

    glBindFramebuffer_(kFramebuffer, (GLuint)prevFb);

    if (ixStatus != kFramebufferComplete || vbbStatus != kFramebufferComplete)
    {
        spdlog::warn("DxgiPresenter: FBO incomplete (interop 0x{:x}, virtual back buffer 0x{:x})", ixStatus, vbbStatus);
        return false;
    }
    m_w = w;
    m_h = h;
    return true;
}

void DxgiPresenter::destroySized()
{
    if (m_ixObj && wglDXUnregisterObjectNV_)
        wglDXUnregisterObjectNV_(m_ixDev, m_ixObj);
    m_ixObj = nullptr;
    rel<ID3D11Texture2D>(m_backBuf);
    rel<ID3D11Texture2D>(m_sharedTex);
}

void DxgiPresenter::beginFrame(unsigned width, unsigned height)
{
    if (!m_active || width == 0 || height == 0 || (width == m_w && height == m_h))
        return;   // 0 = minimised: keep the old size until the window comes back

    destroySized();
    if (m_d3dCtx)
        static_cast<ID3D11DeviceContext*>(m_d3dCtx)->ClearState();   // drop any internal refs to the old buffers
    const HRESULT hr = static_cast<IDXGISwapChain1*>(m_swap)->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, m_swapFlags);
    if (FAILED(hr))
        return fallBackToGL("ResizeBuffers", hr);
    if (!createSized(width, height))
        return fallBackToGL("resize re-registration", 0);

    // Re-assert the binding: the FBO object is unchanged, but Irrlicht may have
    // cached nothing about it — rebinding is cheap and makes the next draw safe.
    irr::video::setOpenGLWindowFramebuffer(m_driver, m_vbbFbo);
    spdlog::info("DxgiPresenter: resized to {}x{}", width, height);
}

bool DxgiPresenter::presentHook(void* self)
{
    return static_cast<DxgiPresenter*>(self)->present();
}

bool DxgiPresenter::present()
{
    // Blit is affected by the scissor test and sRGB conversion (not by masks or
    // blending), so neutralise both for the copy and restore them after.
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean srgb    = glIsEnabled(kFramebufferSRGB);
    if (scissor) glDisable(GL_SCISSOR_TEST);
    if (srgb)    glDisable(kFramebufferSRGB);

    // Finished frame -> shared texture, Y-flipped (GL is bottom-up, D3D top-down).
    // The unlock is the guarantee the layered driver path lacks: D3D cannot read
    // the texture until every GL command writing it has completed.
    HANDLE obj = m_ixObj;
    wglDXLockObjectsNV_(m_ixDev, 1, &obj);
    glBindFramebuffer_(kReadFramebuffer, m_vbbFbo);
    glBindFramebuffer_(kDrawFramebuffer, m_ixFbo);
    glBlitFramebuffer_(0, 0, (GLint)m_w, (GLint)m_h, 0, (GLint)m_h, (GLint)m_w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    wglDXUnlockObjectsNV_(m_ixDev, 1, &obj);

    if (scissor) glEnable(GL_SCISSOR_TEST);
    if (srgb)    glEnable(kFramebufferSRGB);

    // Irrlicht believes "the window" is still bound after endScene().
    glBindFramebuffer_(kFramebuffer, m_vbbFbo);

    static_cast<ID3D11DeviceContext*>(m_d3dCtx)->CopyResource(
        static_cast<ID3D11Texture2D*>(m_backBuf), static_cast<ID3D11Texture2D*>(m_sharedTex));

    if (m_dumpAt && ++m_frame == m_dumpAt)
        dumpBackBuffer();

    const UINT sync  = m_vsync ? 1 : 0;
    const UINT flags = (!m_vsync && m_tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0;
    const HRESULT hr = static_cast<IDXGISwapChain1*>(m_swap)->Present(sync, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_INVALID_CALL)
    {
        fallBackToGL("Present", hr);
        return false;
    }
    return true;   // S_OK, DXGI_STATUS_OCCLUDED (minimised / covered) — both fine
}

void DxgiPresenter::requestDump(const char* path, unsigned atFrame)
{
    strncpy_s(m_dumpPath, path, _TRUNCATE);
    m_dumpAt = atFrame ? atFrame : 1;
    m_frame = 0;
}

void DxgiPresenter::dumpBackBuffer()
{
    auto* dev = static_cast<ID3D11Device*>(m_d3d);
    auto* ctx = static_cast<ID3D11DeviceContext*>(m_d3dCtx);
    D3D11_TEXTURE2D_DESC td{};
    static_cast<ID3D11Texture2D*>(m_backBuf)->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging)))
        return;
    ctx->CopyResource(staging, static_cast<ID3D11Texture2D*>(m_backBuf));
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m)))
    {
        FILE* f = nullptr;
        if (fopen_s(&f, m_dumpPath, "wb") == 0 && f)
        {
            const DWORD rowBytes = td.Width * 4, imgBytes = rowBytes * td.Height;
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(fh) + sizeof(ih);
            fh.bfSize = fh.bfOffBits + imgBytes;
            ih.biSize = sizeof(ih);
            ih.biWidth = (LONG)td.Width;
            ih.biHeight = -(LONG)td.Height;   // top-down, like D3D memory
            ih.biPlanes = 1;
            ih.biBitCount = 32;
            ih.biCompression = BI_RGB;
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            for (UINT y = 0; y < td.Height; ++y)
                fwrite(static_cast<const BYTE*>(m.pData) + y * m.RowPitch, 1, rowBytes, f);
            fclose(f);
            spdlog::info("DxgiPresenter: dumped back buffer {}x{} to {}", td.Width, td.Height, m_dumpPath);
        }
        ctx->Unmap(staging, 0);
    }
    staging->Release();
}

void DxgiPresenter::fallBackToGL(const char* why, long hr)
{
    spdlog::error("DxgiPresenter: {} failed (hr=0x{:08x}) — falling back to GL SwapBuffers",
                  why, static_cast<unsigned long>(hr));
    shutdown();
}

void DxgiPresenter::shutdown()
{
    if (m_driver)
    {
        // Give the window back to GL before any FBO it might be bound to dies.
        irr::video::setOpenGLPresentHook(m_driver, nullptr, nullptr);
        irr::video::setOpenGLWindowFramebuffer(m_driver, 0);
    }
    m_active = false;

    // The swap chain was created on this window: a GL SwapBuffers into it would
    // not show. Release it first so plain GL presentation works again after a
    // fallback (DXGI detaches the flip chain when the swap chain is released).
    destroySized();
    if (::wglGetCurrentContext())
    {
        if (m_vbbFbo && glDeleteFramebuffers_)  glDeleteFramebuffers_(1, &m_vbbFbo);
        if (m_ixFbo && glDeleteFramebuffers_)   glDeleteFramebuffers_(1, &m_ixFbo);
        if (m_vbbColor && glDeleteRenderbuffers_) glDeleteRenderbuffers_(1, &m_vbbColor);
        if (m_vbbDepth && glDeleteRenderbuffers_) glDeleteRenderbuffers_(1, &m_vbbDepth);
        if (m_ixRb && glDeleteRenderbuffers_)   glDeleteRenderbuffers_(1, &m_ixRb);
    }
    m_vbbFbo = m_ixFbo = m_vbbColor = m_vbbDepth = m_ixRb = 0;
    if (m_ixDev && wglDXCloseDeviceNV_)
        wglDXCloseDeviceNV_(m_ixDev);
    m_ixDev = nullptr;
    rel<IDXGISwapChain1>(m_swap);
    rel<ID3D11DeviceContext>(m_d3dCtx);
    rel<ID3D11Device>(m_d3d);
    m_driver = nullptr;
}
