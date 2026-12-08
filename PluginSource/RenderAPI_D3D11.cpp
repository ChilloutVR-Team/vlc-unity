#include "RenderAPI.h"
#include "PlatformBase.h"

// Direct3D 11 implementation of RenderAPI.

// #if SUPPORT_D3D11

#include <assert.h>
#include <tchar.h>
#include <windows.h>
#include <d3d11_1.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <vector>
#if SUPPORT_D3D12
#include <d3d12.h>
#endif
#include <d3dcompiler.h>
#if defined(SHOW_WATERMARK)
#include <d2d1.h>
#include <dwrite.h>
#endif // SHOW_WATERMARK
#include "Unity/IUnityGraphicsD3D11.h"
#if SUPPORT_D3D12
#include "Unity/IUnityGraphicsD3D12.h"
#endif
#include "Log.h"
#include "TrialWatermark.h"

#include <dxgi1_2.h>

#include <memory>
#include <random>
#include <thread>

typedef const char* (CDECL *PFN_wine_get_version)(void);

static bool IsWine()
{
    HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
    if (!hNtdll) return false;
    PFN_wine_get_version pfn = (PFN_wine_get_version)GetProcAddress(hNtdll, "wine_get_version");
    return pfn != nullptr;
}

#if defined(SHOW_WATERMARK)
static int64_t getCurrentTimeMs()
{
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}
#endif

// Watermark position enum
enum class WatermarkPosition
{
    BOTTOM_CENTER = 0,
    CENTER = 1,
    TOP_CENTER = 2
};

// Stage 1: Exclusive VLC A/B render target (never accessed by Unity)
struct VlcRenderBuffer
{
    ID3D11Texture2D*        texture         = nullptr;
    ID3D11RenderTargetView* rtv             = nullptr;
    unsigned                width           = 0;
    unsigned                height          = 0;
#if defined(SHOW_WATERMARK)
    ID2D1RenderTarget*      d2dRenderTarget = nullptr;
    ID2D1SolidColorBrush*   textBrush       = nullptr;
#endif

    void Cleanup()
    {
#if defined(SHOW_WATERMARK)
        if (textBrush)       { textBrush->Release();       textBrush = nullptr; }
        if (d2dRenderTarget) { d2dRenderTarget->Release(); d2dRenderTarget = nullptr; }
#endif
        if (rtv)     { rtv->Release();     rtv = nullptr; }
        if (texture) { texture->Release(); texture = nullptr; }
        width = 0;
        height = 0;
    }

    bool Init(unsigned w, unsigned h, DXGI_FORMAT format, ID3D11Device* vlcDevice
#if defined(SHOW_WATERMARK)
              , ID2D1Factory* d2dFactory, IDWriteTextFormat* textFormat
#endif
             )
    {
        Cleanup();
        if (!vlcDevice || w == 0 || h == 0)
            return false;

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width              = w;
        desc.Height             = h;
        desc.MipLevels          = 1;
        desc.ArraySize          = 1;
        desc.Format             = format;
        desc.SampleDesc.Count   = 1;
        desc.Usage              = D3D11_USAGE_DEFAULT;
        desc.BindFlags          = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags     = 0;
        desc.MiscFlags          = 0; // Private to VLC device

        HRESULT hr = vlcDevice->CreateTexture2D(&desc, nullptr, &texture);
        if (FAILED(hr) || !texture)
        {
            DEBUG("[D3D11] VlcRenderBuffer CreateTexture2D FAILED: 0x%lx\n", hr);
            return false;
        }

        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
        rtvDesc.Format        = format;
        rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

        hr = vlcDevice->CreateRenderTargetView(texture, &rtvDesc, &rtv);
        if (FAILED(hr) || !rtv)
        {
            DEBUG("[D3D11] VlcRenderBuffer CreateRenderTargetView FAILED: 0x%lx\n", hr);
            Cleanup();
            return false;
        }

        width  = w;
        height = h;

#if defined(SHOW_WATERMARK)
        if (d2dFactory && textFormat)
        {
            IDXGISurface* dxgiSurface = nullptr;
            if (SUCCEEDED(texture->QueryInterface(__uuidof(IDXGISurface), (void**)&dxgiSurface)) && dxgiSurface)
            {
                D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
                    D2D1_RENDER_TARGET_TYPE_DEFAULT,
                    D2D1::PixelFormat(DXGI_FORMAT_R8G8B8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)
                );
                if (SUCCEEDED(d2dFactory->CreateDxgiSurfaceRenderTarget(dxgiSurface, rtProps, &d2dRenderTarget)) && d2dRenderTarget)
                {
                    if (FAILED(d2dRenderTarget->CreateSolidColorBrush(
                        D2D1::ColorF(255.0f / 255.0f, 102.0f / 255.0f, 0.0f / 255.0f, 1.0f), &textBrush)))
                    {
                        d2dRenderTarget->Release();
                        d2dRenderTarget = nullptr;
                    }
                }
                dxgiSurface->Release();
            }
        }
#endif
        return true;
    }
};

// Stage 2: Unity-accessible texture slot populated via GPU CopyResource from VLC's A/B buffer
enum class UnitySlotState : uint8_t
{
    Empty = 0,      // Available for VLC to copy a finished A/B buffer into
    CopyInFlight,   // CopyResource submitted; waiting on GPU copyDoneQuery
    Ready           // GPU copy finished; safe for Unity to sample
};

class UnityTextureSlot
{
public:
    HANDLE           m_sharedHandle = nullptr;
    bool             m_isNTHandle   = false;
    unsigned         width          = 0;
    unsigned         height         = 0;
    int              rwt_bit_depth  = 8;

    UnitySlotState   state          = UnitySlotState::Empty;
    uint64_t         sequence       = 0;
    ID3D11Texture2D* textureVLC     = nullptr; // VLC-device handle for CopyResource destination
    ID3D11Query*     copyDoneQuery  = nullptr; // D3D11_QUERY_EVENT tracking CopyResource completion

    void Cleanup();
    void Update(unsigned width, unsigned height, IUnknown* d3deviceUnity, ID3D11Device* d3deviceVLC,
                bool& useNTHandle, bool isLinear);
    void* GetUnityTexture();
    ID3D11Texture2D* GetTexture2D() const { return m_textureUnity11; }

private:
    bool Update11(unsigned width, unsigned height, DXGI_FORMAT renderFormat, ID3D11Device* d3deviceUnity, bool& useNTHandle);
#if SUPPORT_D3D12
    bool Update12(unsigned width, unsigned height, DXGI_FORMAT renderFormat, ID3D12Device* d3deviceUnity);
#endif

    ID3D11Texture2D*          m_textureUnity11       = nullptr;
    ID3D11ShaderResourceView* m_textureShaderInput11 = nullptr;
#if SUPPORT_D3D12
    bool                      is_d3d12               = false;
    ID3D12Resource*           m_textureUnity12       = nullptr;
#endif
};

class RenderAPI_D3D11 : public RenderAPI
{
public:
    RenderAPI_D3D11(UnityGfxRenderer apiType);
    ~RenderAPI_D3D11();

    virtual void setVlcContext(libvlc_media_player_t* mp) override;
    virtual void unsetVlcContext(libvlc_media_player_t* mp) override;
    virtual void ProcessDeviceEvent(UnityGfxDeviceEventType type, IUnityInterfaces* interfaces) override;
    void* getVideoFrame(unsigned width, unsigned height, bool* out_updated) override;
    void setColorSpace(int color_space) override;
    void setbitDepthFormat(int bit_depth) override;

    /* VLC callbacks */
    bool UpdateOutput(const libvlc_video_render_cfg_t* cfg, libvlc_video_output_cfg_t* out);
    void Swap();
    bool MakeCurrent(bool enter);
    bool SelectPlane(size_t plane, void* output);
    bool Setup(const libvlc_video_setup_device_cfg_t* cfg, libvlc_video_setup_device_info_t* out);
    void Cleanup();
    void Report(
        libvlc_video_output_resize_cb report_size_change,
        libvlc_video_output_mouse_move_cb report_mouse_move,
        libvlc_video_output_mouse_press_cb report_mouse_press,
        libvlc_video_output_mouse_release_cb report_mouse_release,
        void* report_opaque);

    bool m_useNTHandle = true;

private:
    // 5 reusable Unity slots guarantee >= 3 completed frames remain retained for Unity's
    // GPU pipeline while VLC always has a free slot to copy the next A/B buffer into.
    static constexpr int kUnityPoolSize  = 5;
    static constexpr int kMinRetainedReady = 3;

    // Stage 1: VLC-exclusive A/B double buffer
    VlcRenderBuffer  m_vlcBuffers[2];
    int              m_vlcWriteIndex    = 0;
    VlcRenderBuffer* m_currentVlcBuffer = nullptr;

    // Stage 2: Unity-side texture pool
    std::unique_ptr<UnityTextureSlot> m_unityPool[kUnityPoolSize];
    uint64_t          m_nextFrameSequence    = 0;
    uint64_t          m_lastConsumedSequence = 0;
    UnityTextureSlot* m_lastPresentedSlot    = nullptr;

    // Wine/Proton software fallback buffers
    std::vector<uint8_t> m_swPixelBuffers[2];
    int  m_swWriteIndex  = 0;
    int  m_swReadIndex   = 1;
    CRITICAL_SECTION m_swLock;
    bool m_hasNewSwFrame = false;

    void CreateResources();
    void ReleaseResources();
    void Update(UINT width, UINT height);

    // Must be called with m_outputLock held
    void PollCompletedCopiesLocked();
    void TrimOldReadySlotsLocked(int maxKeep);
    UnityTextureSlot* AcquireCopyDestinationLocked();

    UnityGfxRenderer m_unityRendererType = kUnityGfxRendererNull;

    /* Unity side resources */
    IUnknown* m_d3deviceUnity = nullptr;

    /* VLC side resources */
    ID3D11Device*        m_d3deviceVLC = nullptr;
    ID3D11DeviceContext* m_d3dctxVLC   = nullptr;

#if defined(SHOW_WATERMARK)
    ID2D1Factory*      d2dFactory          = nullptr;
    IDWriteFactory*    dwriteFactory       = nullptr;
    IDWriteTextFormat* textFormat          = nullptr;
    IDWriteTextFormat* countdownTextFormat = nullptr;
    float fontSize = 180.0f;
    float countdownFontSize = 48.0f;
    WatermarkPosition m_watermarkPosition   = WatermarkPosition::BOTTOM_CENTER;
    int64_t           m_lastWatermarkMoveMs = 0;
    static const int64_t WATERMARK_REPOSITION_INTERVAL_MS = 2500;
#endif

    CRITICAL_SECTION m_sizeLock;
    unsigned m_width  = 0;
    unsigned m_height = 0;
    libvlc_video_output_resize_cb m_ReportSize = nullptr;
    void* m_reportOpaque = nullptr;
    const FLOAT blackRGBA[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    CRITICAL_SECTION m_outputLock;

    bool m_linear    = false;
    int  m_bit_depth = 8;

    libvlc_media_player_t* m_mp = nullptr;

#if defined(SHOW_WATERMARK)
    bool m_trialMessageDrawn = false;
    ID3D11Texture2D*          m_trialTexture       = nullptr;
    ID3D11ShaderResourceView* m_trialTextureView   = nullptr;
    ID2D1RenderTarget*        m_trialD2DTarget     = nullptr;
    ID2D1SolidColorBrush*     m_trialBrush         = nullptr;
    unsigned m_trialTextureWidth  = 0;
    unsigned m_trialTextureHeight = 0;

    bool ensureTrialTexture(unsigned width, unsigned height);
    void releaseTrialTexture();
#endif
};

// VLC C-style callbacks
bool UpdateOutput_cb(void* opaque, const libvlc_video_render_cfg_t* cfg, libvlc_video_output_cfg_t* out)
{
    RenderAPI_D3D11* me = reinterpret_cast<RenderAPI_D3D11*>(opaque);
    return me->UpdateOutput(cfg, out);
}

void Swap_cb(void* opaque)
{
    RenderAPI_D3D11* me = reinterpret_cast<RenderAPI_D3D11*>(opaque);
    me->Swap();
}

bool MakeCurrent_cb(void* opaque, bool enter)
{
    RenderAPI_D3D11* me = reinterpret_cast<RenderAPI_D3D11*>(opaque);
    return me->MakeCurrent(enter);
}

bool SelectPlane_cb(void* opaque, size_t plane, void* output)
{
    return reinterpret_cast<RenderAPI_D3D11*>(opaque)->SelectPlane(plane, output);
}

bool Setup_cb(void** opaque, const libvlc_video_setup_device_cfg_t* cfg, libvlc_video_setup_device_info_t* out)
{
    RenderAPI_D3D11* me = reinterpret_cast<RenderAPI_D3D11*>(*opaque);
    return me->Setup(cfg, out);
}

void Cleanup_cb(void* opaque)
{
    RenderAPI_D3D11* me = reinterpret_cast<RenderAPI_D3D11*>(opaque);
    me->Cleanup();
}

void Report_cb(void* opaque,
               libvlc_video_output_resize_cb report_size_change,
               libvlc_video_output_mouse_move_cb report_mouse_move,
               libvlc_video_output_mouse_press_cb report_mouse_press,
               libvlc_video_output_mouse_release_cb report_mouse_release,
               void* report_opaque)
{
    RenderAPI_D3D11* me = reinterpret_cast<RenderAPI_D3D11*>(opaque);
    me->Report(report_size_change, report_mouse_move, report_mouse_press, report_mouse_release, report_opaque);
}

RenderAPI* CreateRenderAPI_D3D11(UnityGfxRenderer apiType)
{
    return new RenderAPI_D3D11(apiType);
}

RenderAPI_D3D11::RenderAPI_D3D11(UnityGfxRenderer apiType)
    : m_unityRendererType(apiType)
{
    ZeroMemory(&m_sizeLock, sizeof(CRITICAL_SECTION));
    InitializeCriticalSection(&m_sizeLock);
    ZeroMemory(&m_outputLock, sizeof(CRITICAL_SECTION));
    InitializeCriticalSection(&m_outputLock);
    InitializeCriticalSection(&m_swLock);

    for (int i = 0; i < kUnityPoolSize; ++i)
    {
        m_unityPool[i].reset(new UnityTextureSlot());
        m_unityPool[i]->rwt_bit_depth = m_bit_depth;
    }
}

RenderAPI_D3D11::~RenderAPI_D3D11()
{
    DeleteCriticalSection(&m_sizeLock);
    DeleteCriticalSection(&m_outputLock);
    DeleteCriticalSection(&m_swLock);
}

void RenderAPI_D3D11::Cleanup()
{
    EnterCriticalSection(&m_outputLock);
    m_currentVlcBuffer  = nullptr;
    m_lastPresentedSlot = nullptr;
    m_vlcBuffers[0].Cleanup();
    m_vlcBuffers[1].Cleanup();
    for (int i = 0; i < kUnityPoolSize; ++i)
    {
        if (m_unityPool[i])
            m_unityPool[i]->Cleanup();
    }
    LeaveCriticalSection(&m_outputLock);
}

void RenderAPI_D3D11::setVlcContext(libvlc_media_player_t* mp)
{
    DEBUG("[D3D11] Subscribing output callbacks %p \n", this);

    m_mp = mp;

    CreateResources();

    if (IsWine())
    {
        DEBUG("[D3D11] Wine/Proton detected. Setting up dynamic double-buffered software pipeline.\n");

        libvlc_video_set_callbacks(
            mp,
            [](void* opaque, void** planes) -> void* {
                RenderAPI_D3D11* me = reinterpret_cast<RenderAPI_D3D11*>(opaque);
                EnterCriticalSection(&me->m_swLock);
                size_t reqSize = me->m_width * me->m_height * 4;
                if (me->m_swPixelBuffers[me->m_swWriteIndex].size() < reqSize && reqSize > 0)
                {
                    me->m_swPixelBuffers[me->m_swWriteIndex].resize(reqSize, 0);
                }
                *planes = me->m_swPixelBuffers[me->m_swWriteIndex].empty()
                    ? nullptr
                    : me->m_swPixelBuffers[me->m_swWriteIndex].data();
                LeaveCriticalSection(&me->m_swLock);
                return nullptr;
            },
            [](void* opaque, void* picture, void* const* planes) {
                (void)picture; (void)planes;
                RenderAPI_D3D11* me = reinterpret_cast<RenderAPI_D3D11*>(opaque);
                EnterCriticalSection(&me->m_swLock);
                me->m_hasNewSwFrame = true;
                me->m_swWriteIndex = 1 - me->m_swWriteIndex;
                LeaveCriticalSection(&me->m_swLock);
            },
            nullptr,
            this
        );

        libvlc_video_set_format_callbacks(
            mp,
            [](void** opaque, char* chroma, unsigned* width, unsigned* height, unsigned* pitches, unsigned* lines) -> unsigned {
                RenderAPI_D3D11* me = reinterpret_cast<RenderAPI_D3D11*>(*opaque);

                memcpy(chroma, "RGBA", 4);
                *pitches = (*width) * 4;
                *lines   = *height;

                EnterCriticalSection(&me->m_swLock);
                me->m_width  = *width;
                me->m_height = *height;

                size_t requiredBytes = (*width) * (*height) * 4;
                me->m_swPixelBuffers[0].resize(requiredBytes, 0);
                me->m_swPixelBuffers[1].resize(requiredBytes, 0);
                LeaveCriticalSection(&me->m_swLock);

                return 1;
            },
            nullptr
        );

        return;
    }

    libvlc_video_set_output_callbacks(mp, libvlc_video_engine_d3d11,
                                      Setup_cb, Cleanup_cb, Report_cb, UpdateOutput_cb,
                                      Swap_cb, MakeCurrent_cb, nullptr, nullptr, SelectPlane_cb,
                                      this);
}

void RenderAPI_D3D11::unsetVlcContext(libvlc_media_player_t* mp)
{
    DEBUG("[D3D11] Unsubscribing to output callbacks %p \n", this);

    libvlc_video_set_output_callbacks(mp, libvlc_video_engine_disable,
                                      Setup_cb, Cleanup_cb, Report_cb, UpdateOutput_cb,
                                      Swap_cb, MakeCurrent_cb, nullptr, nullptr, SelectPlane_cb,
                                      this);

    ReleaseResources();
}

void RenderAPI_D3D11::ProcessDeviceEvent(UnityGfxDeviceEventType type, IUnityInterfaces* interfaces)
{
    DEBUG("Entering ProcessDeviceEvent \n");

    switch (type)
    {
        case kUnityGfxDeviceEventInitialize:
        {
            m_d3deviceUnity = NULL;
#if SUPPORT_D3D12
            if (m_unityRendererType == kUnityGfxRendererD3D12)
            {
                IUnityGraphicsD3D12v2* d3d12v2 = interfaces->Get<IUnityGraphicsD3D12v2>();
                if (d3d12v2 != NULL)
                    m_d3deviceUnity = (IUnknown*)d3d12v2->GetDevice();

                if (m_d3deviceUnity == NULL)
                {
                    IUnityGraphicsD3D12* d3d12 = interfaces->Get<IUnityGraphicsD3D12>();
                    if (d3d12 != NULL)
                        m_d3deviceUnity = (IUnknown*)d3d12->GetDevice();
                }
                if (m_d3deviceUnity != NULL)
                    DEBUG("Using Direct3D 12\n");
            }
#endif
            if (m_d3deviceUnity == NULL)
            {
                IUnityGraphicsD3D11* d3d11 = interfaces->Get<IUnityGraphicsD3D11>();
                if (d3d11 != NULL)
                    m_d3deviceUnity = (IUnknown*)d3d11->GetDevice();
                if (m_d3deviceUnity != NULL)
                {
#if SUPPORT_D3D12
                    if (m_unityRendererType == kUnityGfxRendererD3D12)
                        DEBUG("Using Direct3D 11 (fallback)\n");
                    else
#endif
                        DEBUG("Using Direct3D 11\n");
                }
            }
            if (m_d3deviceUnity == NULL)
            {
                DEBUG("Could not retrieve d3device\n");
                return;
            }
            break;
        }
        case kUnityGfxDeviceEventShutdown:
        {
            ReleaseResources();
            break;
        }
        case kUnityGfxDeviceEventAfterReset:
        case kUnityGfxDeviceEventBeforeReset:
            break;
    }
}

void RenderAPI_D3D11::Update(UINT width, UINT height)
{
    EnterCriticalSection(&m_outputLock);
    m_width  = width;
    m_height = height;

    DXGI_FORMAT vlcFormat;
    if (m_bit_depth == 16)
        vlcFormat = DXGI_FORMAT_R16G16B16A16_UNORM;
    else
        vlcFormat = m_linear ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;

    // Initialize VLC's exclusive A/B double buffer
    for (int i = 0; i < 2; ++i)
    {
#if defined(SHOW_WATERMARK)
        m_vlcBuffers[i].Init(m_width, m_height, vlcFormat, m_d3deviceVLC, d2dFactory, textFormat);
#else
        m_vlcBuffers[i].Init(m_width, m_height, vlcFormat, m_d3deviceVLC);
#endif
    }
    m_vlcWriteIndex    = 0;
    m_currentVlcBuffer = nullptr;

    // Initialize Unity's shared texture pool
    for (int i = 0; i < kUnityPoolSize; ++i)
    {
        m_unityPool[i]->rwt_bit_depth = m_bit_depth;
        m_unityPool[i]->Update(m_width, m_height, m_d3deviceUnity, m_d3deviceVLC, m_useNTHandle, m_linear);
    }

    m_nextFrameSequence    = 0;
    m_lastConsumedSequence = 0;
    m_lastPresentedSlot    = nullptr;

    LeaveCriticalSection(&m_outputLock);
}

void RenderAPI_D3D11::PollCompletedCopiesLocked()
{
    if (!m_d3dctxVLC)
        return;

    for (int i = 0; i < kUnityPoolSize; ++i)
    {
        UnityTextureSlot* slot = m_unityPool[i].get();
        if (slot && slot->state == UnitySlotState::CopyInFlight)
        {
            if (!slot->copyDoneQuery)
            {
                slot->state = UnitySlotState::Ready;
            }
            else
            {
                HRESULT hr = m_d3dctxVLC->GetData(
                    slot->copyDoneQuery, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
                if (hr == S_OK)
                {
                    slot->state = UnitySlotState::Ready;
                }
            }
        }
    }
}

void RenderAPI_D3D11::TrimOldReadySlotsLocked(int maxKeep)
{
    UnityTextureSlot* readySlots[kUnityPoolSize];
    int readyCount = 0;

    for (int i = 0; i < kUnityPoolSize; ++i)
    {
        UnityTextureSlot* slot = m_unityPool[i].get();
        if (slot && slot->state == UnitySlotState::Ready)
        {
            readySlots[readyCount++] = slot;
        }
    }

    if (readyCount <= maxKeep)
        return;

    // Sort ascending by sequence so indices [0 .. readyCount - maxKeep - 1] are the oldest
    std::sort(readySlots, readySlots + readyCount,
        [](const UnityTextureSlot* a, const UnityTextureSlot* b) {
            return a->sequence < b->sequence;
        });

    int toRecycle = readyCount - maxKeep;
    for (int i = 0; i < toRecycle; ++i)
    {
        readySlots[i]->state    = UnitySlotState::Empty;
        readySlots[i]->sequence = 0;
    }
}

UnityTextureSlot* RenderAPI_D3D11::AcquireCopyDestinationLocked()
{
    // 1. Prefer an Empty slot
    for (int i = 0; i < kUnityPoolSize; ++i)
    {
        UnityTextureSlot* slot = m_unityPool[i].get();
        if (slot && slot->state == UnitySlotState::Empty && slot->textureVLC != nullptr)
            return slot;
    }

    // 2. Reclaim the oldest CopyInFlight slot if all remaining slots are Ready (3) + CopyInFlight (2)
    UnityTextureSlot* oldestInFlight = nullptr;
    for (int i = 0; i < kUnityPoolSize; ++i)
    {
        UnityTextureSlot* slot = m_unityPool[i].get();
        if (slot && slot->state == UnitySlotState::CopyInFlight && slot->textureVLC != nullptr)
        {
            if (!oldestInFlight || slot->sequence < oldestInFlight->sequence)
                oldestInFlight = slot;
        }
    }
    if (oldestInFlight)
        return oldestInFlight;

    // 3. Last-resort fallback: oldest Ready slot (never happens with kUnityPoolSize = 5 and maxKeep = 3)
    UnityTextureSlot* oldestReady = nullptr;
    for (int i = 0; i < kUnityPoolSize; ++i)
    {
        UnityTextureSlot* slot = m_unityPool[i].get();
        if (slot && slot->state == UnitySlotState::Ready && slot->textureVLC != nullptr)
        {
            if (!oldestReady || slot->sequence < oldestReady->sequence)
                oldestReady = slot;
        }
    }
    return oldestReady;
}

bool UnityTextureSlot::Update11(unsigned width, unsigned height, DXGI_FORMAT renderFormat, ID3D11Device* d3deviceUnity, bool& useNTHandle)
{
    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.MipLevels          = 1;
    texDesc.SampleDesc.Count   = 1;
    texDesc.BindFlags          = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    texDesc.Usage              = D3D11_USAGE_DEFAULT;
    texDesc.CPUAccessFlags     = 0;
    texDesc.ArraySize          = 1;
    texDesc.Format             = renderFormat;
    texDesc.Height             = height;
    texDesc.Width              = width;

    bool isWineEnv = IsWine();
    if (!isWineEnv)
    {
        texDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        if (useNTHandle)
            texDesc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    }
    else
    {
        texDesc.MiscFlags = 0;
    }

    HRESULT hr = d3deviceUnity->CreateTexture2D(&texDesc, NULL, &m_textureUnity11);
    if (FAILED(hr) && useNTHandle)
    {
        texDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        hr = d3deviceUnity->CreateTexture2D(&texDesc, NULL, &m_textureUnity11);
        if (SUCCEEDED(hr))
            useNTHandle = false;
    }
    if (FAILED(hr))
    {
        DEBUG("CreateTexture2D FAILED: 0x%lx (width=%u, height=%u, format=%d, miscFlags=0x%x)\n",
              hr, width, height, renderFormat, texDesc.MiscFlags);
        return false;
    }

    bool sharedHandleAcquired = false;
    m_isNTHandle = false;

    if (isWineEnv)
    {
        sharedHandleAcquired = true;
        m_sharedHandle = nullptr;
    }
    else if (useNTHandle)
    {
        IDXGIResource1* sharedResource = NULL;
        hr = m_textureUnity11->QueryInterface(__uuidof(IDXGIResource1), (void**)&sharedResource);
        if (SUCCEEDED(hr) && sharedResource)
        {
            hr = sharedResource->CreateSharedHandle(
                NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &m_sharedHandle);
            if (SUCCEEDED(hr))
            {
                m_isNTHandle = true;
                sharedHandleAcquired = true;
            }
            sharedResource->Release();
        }
    }

    if (!sharedHandleAcquired)
    {
        IDXGIResource* sharedResource = NULL;
        hr = m_textureUnity11->QueryInterface(__uuidof(IDXGIResource), (void**)&sharedResource);
        if (SUCCEEDED(hr) && sharedResource)
        {
            hr = sharedResource->GetSharedHandle(&m_sharedHandle);
            if (SUCCEEDED(hr))
            {
                m_isNTHandle = false;
                sharedHandleAcquired = true;
                useNTHandle = false;
            }
            sharedResource->Release();
        }
    }

    if (!sharedHandleAcquired)
    {
        DEBUG("Failed to acquire shared handle via any method\n");
        m_textureUnity11->Release();
        m_textureUnity11 = nullptr;
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC resviewDesc = {};
    resviewDesc.ViewDimension        = D3D11_SRV_DIMENSION_TEXTURE2D;
    resviewDesc.Texture2D.MipLevels  = 1;
    resviewDesc.Format               = texDesc.Format;
    hr = d3deviceUnity->CreateShaderResourceView(m_textureUnity11, &resviewDesc, &m_textureShaderInput11);
    if (FAILED(hr))
    {
        DEBUG("CreateShaderResourceView FAILED: 0x%lx (format=%d)\n", hr, resviewDesc.Format);
        if (m_isNTHandle)
            CloseHandle(m_sharedHandle);
        m_sharedHandle = nullptr;
        m_textureUnity11->Release();
        m_textureUnity11 = nullptr;
        return false;
    }

    return true;
}

#if SUPPORT_D3D12
bool UnityTextureSlot::Update12(unsigned width, unsigned height, DXGI_FORMAT renderFormat, ID3D12Device* d3deviceUnity)
{
    D3D12_HEAP_PROPERTIES heapProps = {};
    heapProps.Type                 = D3D12_HEAP_TYPE_DEFAULT;
    heapProps.CPUPageProperty      = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heapProps.CreationNodeMask     = 1;
    heapProps.VisibleNodeMask      = 1;

    D3D12_RESOURCE_DESC texDesc = {};
    texDesc.Dimension          = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Alignment          = 0;
    texDesc.Width              = width;
    texDesc.Height             = height;
    texDesc.DepthOrArraySize   = 1;
    texDesc.MipLevels          = 1;
    texDesc.Format             = renderFormat;
    texDesc.SampleDesc.Count   = 1;
    texDesc.SampleDesc.Quality = 0;
    texDesc.Layout             = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texDesc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                                 D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    D3D12_CLEAR_VALUE clearValue = {};
    clearValue.Format   = renderFormat;
    clearValue.Color[0] = 0.0f;
    clearValue.Color[1] = 0.0f;
    clearValue.Color[2] = 0.0f;
    clearValue.Color[3] = 1.0f;

    HRESULT hr = d3deviceUnity->CreateCommittedResource(
        &heapProps, D3D12_HEAP_FLAG_SHARED, &texDesc,
        D3D12_RESOURCE_STATE_RENDER_TARGET, &clearValue, IID_PPV_ARGS(&m_textureUnity12));
    if (FAILED(hr))
    {
        DEBUG("CreateCommittedResource FAILED \n");
        return false;
    }

    hr = d3deviceUnity->CreateSharedHandle(m_textureUnity12, NULL, GENERIC_ALL, NULL, &m_sharedHandle);
    if (FAILED(hr))
    {
        DEBUG("CreateSharedHandle FAILED \n");
        m_textureUnity12->Release();
        m_textureUnity12 = nullptr;
        return false;
    }

    m_isNTHandle = true;
    return true;
}
#endif

void UnityTextureSlot::Update(unsigned width, unsigned height, IUnknown* d3deviceUnity, ID3D11Device* d3deviceVLC,
                              bool& useNTHandle, bool isLinear)
{
    Cleanup();

    DXGI_FORMAT renderFormat;
    if (rwt_bit_depth == 16)
        renderFormat = DXGI_FORMAT_R16G16B16A16_UNORM;
    else
        renderFormat = isLinear ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;

    this->width  = width;
    this->height = height;

    HRESULT hr;
    bool succeeded = false;
#if SUPPORT_D3D12
    is_d3d12 = false;
    ID3D12Device* d3deviceUnity12 = nullptr;
    hr = d3deviceUnity->QueryInterface(&d3deviceUnity12);
    if (SUCCEEDED(hr))
    {
        is_d3d12 = true;
        succeeded = Update12(width, height, renderFormat, d3deviceUnity12);
        d3deviceUnity12->Release();
    }
    else
#endif
    {
        ID3D11Device* d3deviceUnity11 = nullptr;
        hr = d3deviceUnity->QueryInterface(&d3deviceUnity11);
        if (SUCCEEDED(hr))
        {
            succeeded = Update11(width, height, renderFormat, d3deviceUnity11, useNTHandle);
            d3deviceUnity11->Release();
        }
    }
    if (!succeeded)
        return;

    if (d3deviceVLC)
    {
        ID3D11Device* d3d11UnityDevice = nullptr;
        d3deviceUnity->QueryInterface(__uuidof(ID3D11Device), (void**)&d3d11UnityDevice);

        if (d3d11UnityDevice && d3d11UnityDevice == d3deviceVLC)
        {
            textureVLC = m_textureUnity11;
            if (textureVLC) textureVLC->AddRef();
            d3d11UnityDevice->Release();
        }
        else
        {
            if (d3d11UnityDevice) d3d11UnityDevice->Release();

            if (m_isNTHandle)
            {
                ID3D11Device1* d3d11VLC1 = nullptr;
                hr = d3deviceVLC->QueryInterface(__uuidof(ID3D11Device1), (void**)&d3d11VLC1);
                if (SUCCEEDED(hr) && d3d11VLC1)
                {
                    hr = d3d11VLC1->OpenSharedResource1(
                        m_sharedHandle, __uuidof(ID3D11Texture2D), (void**)&textureVLC);
                    if (FAILED(hr))
                    {
                        DEBUG("OpenSharedResource1 FAILED: 0x%lx\n", hr);
                        textureVLC = nullptr;
                    }
                    d3d11VLC1->Release();
                }
            }
            else
            {
                hr = d3deviceVLC->OpenSharedResource(
                    m_sharedHandle, __uuidof(ID3D11Texture2D), (void**)&textureVLC);
                if (FAILED(hr))
                {
                    DEBUG("OpenSharedResource FAILED: 0x%lx\n", hr);
                    textureVLC = nullptr;
                }
            }
        }

        D3D11_QUERY_DESC queryDesc = {};
        queryDesc.Query     = D3D11_QUERY_EVENT;
        queryDesc.MiscFlags = 0;
        if (FAILED(d3deviceVLC->CreateQuery(&queryDesc, &copyDoneQuery)))
        {
            DEBUG("CreateQuery(D3D11_QUERY_EVENT) FAILED\n");
            copyDoneQuery = nullptr;
        }
    }

    state    = UnitySlotState::Empty;
    sequence = 0;
}

void* UnityTextureSlot::GetUnityTexture()
{
#if SUPPORT_D3D12
    return is_d3d12 ? (void*)m_textureUnity12 : (void*)m_textureShaderInput11;
#else
    return (void*)m_textureShaderInput11;
#endif
}

void UnityTextureSlot::Cleanup()
{
    if (copyDoneQuery)
    {
        copyDoneQuery->Release();
        copyDoneQuery = nullptr;
    }
    if (textureVLC)
    {
        textureVLC->Release();
        textureVLC = nullptr;
    }
#if SUPPORT_D3D12
    if (m_textureUnity12)
    {
        m_textureUnity12->Release();
        m_textureUnity12 = nullptr;
    }
#endif
    if (m_textureShaderInput11)
    {
        m_textureShaderInput11->Release();
        m_textureShaderInput11 = nullptr;
    }
    if (m_textureUnity11)
    {
        m_textureUnity11->Release();
        m_textureUnity11 = nullptr;
    }
    if (m_sharedHandle)
    {
        if (m_isNTHandle)
            CloseHandle(m_sharedHandle);
        m_sharedHandle = nullptr;
    }

    state        = UnitySlotState::Empty;
    sequence     = 0;
    m_isNTHandle = false;
}

void RenderAPI_D3D11::CreateResources()
{
    DEBUG("Entering CreateResources \n");

    if (m_d3deviceUnity == NULL)
    {
        DEBUG("Could not retrieve unity d3device %p, aborting... \n", m_d3deviceUnity);
        return;
    }

    if (IsWine())
    {
        DEBUG("[D3D11] Wine/Proton detected! Using Unity's D3D11 device directly.\n");
        ID3D11Device* unityDevice = nullptr;
        HRESULT hrWine = m_d3deviceUnity->QueryInterface(__uuidof(ID3D11Device), (void**)&unityDevice);
        if (SUCCEEDED(hrWine) && unityDevice)
        {
            m_d3deviceVLC = unityDevice;
            m_d3deviceVLC->GetImmediateContext(&m_d3dctxVLC);

            ID3D10Multithread* pMultithread = nullptr;
            if (SUCCEEDED(m_d3dctxVLC->QueryInterface(&pMultithread)))
            {
                pMultithread->SetMultithreadProtected(TRUE);
                pMultithread->Release();
            }
            DEBUG("Exiting CreateResources (Wine single-device mode).\n");
            return;
        }
    }

    HRESULT hr;

    UINT creationFlags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#ifndef NDEBUG
    creationFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    creationFlags |= D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    static D3D_FEATURE_LEVEL D3D11_features[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1
    };

    D3D_FEATURE_LEVEL featureLevel;

    IDXGIDevice* dxgiDevice = nullptr;
    IDXGIAdapter* adapter = nullptr;
    hr = m_d3deviceUnity->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
    if (SUCCEEDED(hr) && dxgiDevice)
    {
        hr = dxgiDevice->GetAdapter(&adapter);
        if (FAILED(hr))
        {
            DEBUG("Failed to get Unity's adapter: 0x%lx\n", hr);
            adapter = nullptr;
        }
        dxgiDevice->Release();
    }

    if (adapter)
    {
        hr = D3D11CreateDevice(adapter,
                               D3D_DRIVER_TYPE_UNKNOWN,
                               NULL,
                               creationFlags,
                               NULL, 0,
                               D3D11_SDK_VERSION,
                               &m_d3deviceVLC,
                               &featureLevel,
                               &m_d3dctxVLC);

        if (SUCCEEDED(hr) && featureLevel < D3D_FEATURE_LEVEL_10_0)
        {
            m_d3dctxVLC->Release(); m_d3dctxVLC = NULL;
            m_d3deviceVLC->Release(); m_d3deviceVLC = NULL;
            hr = E_FAIL;
        }

        if (FAILED(hr))
        {
            UINT fallbackFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifndef NDEBUG
            fallbackFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
            hr = D3D11CreateDevice(adapter,
                                   D3D_DRIVER_TYPE_UNKNOWN,
                                   NULL,
                                   fallbackFlags,
                                   NULL, 0,
                                   D3D11_SDK_VERSION,
                                   &m_d3deviceVLC,
                                   &featureLevel,
                                   &m_d3dctxVLC);
        }

        if (FAILED(hr))
        {
            m_d3deviceVLC = NULL;
            m_d3dctxVLC   = NULL;
        }
        adapter->Release();
    }

    if (!m_d3deviceVLC)
    {
        hr = D3D11CreateDevice(NULL,
                               D3D_DRIVER_TYPE_HARDWARE,
                               NULL,
                               creationFlags,
                               D3D11_features, ARRAYSIZE(D3D11_features),
                               D3D11_SDK_VERSION,
                               &m_d3deviceVLC,
                               &featureLevel,
                               &m_d3dctxVLC);

        if (FAILED(hr))
        {
            DEBUG("Failed to create D3D11 hardware device: 0x%lx\n", hr);
            m_d3deviceVLC = NULL;
            m_d3dctxVLC   = NULL;
            return;
        }
    }

    ID3D10Multithread* pMultithread = nullptr;
    if (SUCCEEDED(m_d3dctxVLC->QueryInterface(&pMultithread)))
    {
        pMultithread->SetMultithreadProtected(TRUE);
        pMultithread->Release();
    }

#if defined(SHOW_WATERMARK)
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, &d2dFactory);
    if (SUCCEEDED(hr))
    {
        hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&dwriteFactory);
        if (FAILED(hr))
        {
            if (d2dFactory) d2dFactory->Release();
            d2dFactory = nullptr;
        }
    }

    if (SUCCEEDED(hr) && dwriteFactory)
    {
        hr = dwriteFactory->CreateTextFormat(
            L"Arial", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, fontSize, L"en-us", &textFormat);
        if (FAILED(hr))
        {
            if (dwriteFactory) dwriteFactory->Release();
            dwriteFactory = nullptr;
            if (d2dFactory) d2dFactory->Release();
            d2dFactory = nullptr;
        }
    }

    if (SUCCEEDED(hr) && dwriteFactory)
    {
        dwriteFactory->CreateTextFormat(
            L"Arial", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, countdownFontSize, L"en-us", &countdownTextFormat);
    }
#endif

    DEBUG("Exiting CreateResources.\n");
}

void RenderAPI_D3D11::ReleaseResources()
{
    DEBUG("ReleaseResources called \n");

    Cleanup();

#if defined(SHOW_WATERMARK)
    releaseTrialTexture();

    if (countdownTextFormat) { countdownTextFormat->Release(); countdownTextFormat = nullptr; }
    if (textFormat)          { textFormat->Release();          textFormat = nullptr; }
    if (dwriteFactory)       { dwriteFactory->Release();       dwriteFactory = nullptr; }
    if (d2dFactory)          { d2dFactory->Release();          d2dFactory = nullptr; }
#endif

    if (m_d3deviceVLC) { m_d3deviceVLC->Release(); m_d3deviceVLC = nullptr; }
    if (m_d3dctxVLC)   { m_d3dctxVLC->Release();   m_d3dctxVLC = nullptr; }
}

bool RenderAPI_D3D11::UpdateOutput(const libvlc_video_render_cfg_t* cfg, libvlc_video_output_cfg_t* out)
{
    DEBUG("Entering UpdateOutput_cb.\n");

    DXGI_FORMAT renderFormat = (m_bit_depth == 16)
        ? DXGI_FORMAT_R16G16B16A16_UNORM
        : DXGI_FORMAT_R8G8B8A8_UNORM;

    this->Update(cfg->width, cfg->height);

    out->u.dxgi_format = renderFormat;
    out->full_range    = true;
    out->colorspace    = libvlc_video_colorspace_BT709;
    out->primaries     = libvlc_video_primaries_BT709;
    out->transfer      = m_linear ? libvlc_video_transfer_func_LINEAR : libvlc_video_transfer_func_SRGB;
    out->orientation   = libvlc_video_orient_top_right;

    DEBUG("Exiting UpdateOutput_cb \n");
    return true;
}

void RenderAPI_D3D11::Swap()
{
    VlcRenderBuffer* finishedVlcBuf = m_currentVlcBuffer;
    m_currentVlcBuffer = nullptr;

    if (!finishedVlcBuf || !finishedVlcBuf->texture || !m_d3dctxVLC)
        return;

#if defined(SHOW_WATERMARK)
    bool isPaused  = libvlc_unity_trial_is_paused();
    bool isStopped = libvlc_unity_trial_is_stopped();
    bool isPlaying = !isPaused && !isStopped;
    bool trialExpired = false;

    if (isPaused)
        return;

    if (isPlaying)
    {
        trialExpired = !libvlc_unity_trial_tick();
        if (trialExpired && m_mp)
            libvlc_media_player_stop_async(m_mp);

        if (!trialExpired)
        {
            int64_t nowMs = getCurrentTimeMs();
            if (nowMs - m_lastWatermarkMoveMs >= WATERMARK_REPOSITION_INTERVAL_MS)
            {
                m_lastWatermarkMoveMs = nowMs;
                std::random_device rd;
                std::mt19937 gen(rd());
                std::uniform_int_distribution<> dis(0, 2);
                m_watermarkPosition = static_cast<WatermarkPosition>(dis(gen));
            }
        }
    }

    bool showTrialMessage = isStopped || trialExpired;
    if (finishedVlcBuf->d2dRenderTarget && textFormat && finishedVlcBuf->textBrush)
    {
        if (showTrialMessage)
        {
            finishedVlcBuf->d2dRenderTarget->BeginDraw();
            D2D1_MATRIX_3X2_F originalTransform;
            finishedVlcBuf->d2dRenderTarget->GetTransform(&originalTransform);
            finishedVlcBuf->d2dRenderTarget->Clear(D2D1::ColorF(D2D1::ColorF::Black));

            const WCHAR line1[] = L"Trial session expired";
            const WCHAR line2[] = L"Purchase the pro version at https://videolabs.io/store/unity";
            UINT32 line1Length = ARRAYSIZE(line1) - 1;
            UINT32 line2Length = ARRAYSIZE(line2) - 1;

            float maxWidth      = finishedVlcBuf->width * 0.9f;
            float line1FontSize = maxWidth / (line1Length * 0.55f);
            float line2FontSize = maxWidth / (line2Length * 0.55f);
            if (line1FontSize > 72.0f) line1FontSize = 72.0f;
            if (line2FontSize > 36.0f) line2FontSize = 36.0f;
            float lineSpacing = line1FontSize * 0.5f;

            float totalHeight = line1FontSize + lineSpacing + line2FontSize;
            float startY = (finishedVlcBuf->height - totalHeight) / 2.0f;

            D2D1_RECT_F line1Rect = D2D1::RectF(0, startY, (float)finishedVlcBuf->width, startY + line1FontSize * 1.2f);
            D2D1_RECT_F line2Rect = D2D1::RectF(0, startY + line1FontSize + lineSpacing,
                (float)finishedVlcBuf->width, startY + line1FontSize + lineSpacing + line2FontSize * 1.2f);

            float centerX = finishedVlcBuf->width / 2.0f;
            D2D1_MATRIX_3X2_F mirror =
                D2D1::Matrix3x2F::Translation(-centerX, 0.0f) *
                D2D1::Matrix3x2F::Scale(-1.0f, 1.0f, D2D1::Point2F(0.0f, 0.0f)) *
                D2D1::Matrix3x2F::Translation(centerX, 0.0f);
            finishedVlcBuf->d2dRenderTarget->SetTransform(mirror * originalTransform);

            IDWriteTextFormat* line1Format = nullptr;
            IDWriteTextFormat* line2Format = nullptr;
            if (dwriteFactory)
            {
                dwriteFactory->CreateTextFormat(L"Arial", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, line1FontSize, L"en-us", &line1Format);
                dwriteFactory->CreateTextFormat(L"Arial", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, line2FontSize, L"en-us", &line2Format);
                if (line1Format) line1Format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                if (line2Format) line2Format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            }

            finishedVlcBuf->d2dRenderTarget->DrawText(
                line1, line1Length, line1Format ? line1Format : textFormat, line1Rect, finishedVlcBuf->textBrush);
            finishedVlcBuf->d2dRenderTarget->DrawText(
                line2, line2Length, line2Format ? line2Format : countdownTextFormat, line2Rect, finishedVlcBuf->textBrush);

            if (line1Format) line1Format->Release();
            if (line2Format) line2Format->Release();

            finishedVlcBuf->d2dRenderTarget->SetTransform(originalTransform);
            finishedVlcBuf->d2dRenderTarget->EndDraw();
        }
        else if (isPlaying)
        {
            finishedVlcBuf->d2dRenderTarget->BeginDraw();
            D2D1_MATRIX_3X2_F originalTransform;
            finishedVlcBuf->d2dRenderTarget->GetTransform(&originalTransform);

            float padding = 10.0f;
            const WCHAR watermarkText[] = L"Videolabs.io";
            UINT32 textLength = ARRAYSIZE(watermarkText) - 1;
            float approxTextWidth = textLength * (fontSize * 0.5f);

            D2D1_RECT_F textRect;
            switch (m_watermarkPosition)
            {
                case WatermarkPosition::CENTER:
                {
                    float left = (finishedVlcBuf->width - approxTextWidth) / 2.0f;
                    float top  = (finishedVlcBuf->height - fontSize) / 2.0f;
                    textRect = D2D1::RectF(left, top, left + approxTextWidth, top + fontSize);
                    break;
                }
                case WatermarkPosition::TOP_CENTER:
                {
                    float left = (finishedVlcBuf->width - approxTextWidth) / 2.0f;
                    textRect = D2D1::RectF(left, padding, left + approxTextWidth, padding + fontSize);
                    break;
                }
                case WatermarkPosition::BOTTOM_CENTER:
                default:
                {
                    float left = (finishedVlcBuf->width - approxTextWidth) / 2.0f;
                    float top  = finishedVlcBuf->height - fontSize - padding;
                    textRect = D2D1::RectF(left, top, left + approxTextWidth, finishedVlcBuf->height - padding);
                    break;
                }
            }

            float centerX = textRect.left + (textRect.right - textRect.left) / 2.0f;
            D2D1_MATRIX_3X2_F mirrorTransform =
                D2D1::Matrix3x2F::Translation(-centerX, 0.0f) *
                D2D1::Matrix3x2F::Scale(-1.0f, 1.0f, D2D1::Point2F(0.0f, 0.0f)) *
                D2D1::Matrix3x2F::Translation(centerX, 0.0f);
            finishedVlcBuf->d2dRenderTarget->SetTransform(mirrorTransform * originalTransform);

            finishedVlcBuf->d2dRenderTarget->DrawText(
                watermarkText, textLength, textFormat, textRect, finishedVlcBuf->textBrush);
            finishedVlcBuf->d2dRenderTarget->SetTransform(originalTransform);

            if (countdownTextFormat)
            {
                uint32_t secondsRemaining = libvlc_unity_trial_seconds_remaining();
                WCHAR countdownText[32];
                swprintf_s(countdownText, L"Trial: %us", secondsRemaining);
                UINT32 countdownLength = (UINT32)wcslen(countdownText);

                float countdownWidth = countdownLength * (countdownFontSize * 0.5f);
                float left = finishedVlcBuf->width - countdownWidth - padding;
                D2D1_RECT_F countdownRect = D2D1::RectF(
                    left, padding, finishedVlcBuf->width - padding, padding + countdownFontSize);

                float countdownCenterX = countdownRect.left + (countdownRect.right - countdownRect.left) / 2.0f;
                D2D1_MATRIX_3X2_F countdownMirrorTransform =
                    D2D1::Matrix3x2F::Translation(-countdownCenterX, 0.0f) *
                    D2D1::Matrix3x2F::Scale(-1.0f, 1.0f, D2D1::Point2F(0.0f, 0.0f)) *
                    D2D1::Matrix3x2F::Translation(countdownCenterX, 0.0f);
                finishedVlcBuf->d2dRenderTarget->SetTransform(countdownMirrorTransform * originalTransform);

                finishedVlcBuf->d2dRenderTarget->DrawText(
                    countdownText, countdownLength, countdownTextFormat, countdownRect, finishedVlcBuf->textBrush);
                finishedVlcBuf->d2dRenderTarget->SetTransform(originalTransform);
            }

            finishedVlcBuf->d2dRenderTarget->EndDraw();
        }
    }
#endif // SHOW_WATERMARK

    // Copy the finished VLC A/B buffer into a Unity pool slot and record a GPU completion query
    EnterCriticalSection(&m_outputLock);

    PollCompletedCopiesLocked();
    TrimOldReadySlotsLocked(kMinRetainedReady);

    UnityTextureSlot* dstSlot = AcquireCopyDestinationLocked();
    if (dstSlot && dstSlot->textureVLC)
    {
        dstSlot->sequence = ++m_nextFrameSequence;
        dstSlot->state    = UnitySlotState::CopyInFlight;

        m_d3dctxVLC->CopyResource(dstSlot->textureVLC, finishedVlcBuf->texture);
        if (dstSlot->copyDoneQuery)
            m_d3dctxVLC->End(dstSlot->copyDoneQuery);
        m_d3dctxVLC->Flush();

        if (!dstSlot->copyDoneQuery)
            dstSlot->state = UnitySlotState::Ready;
    }

    LeaveCriticalSection(&m_outputLock);

    // Flip VLC's exclusive A/B write buffer for the next frame
    m_vlcWriteIndex = 1 - m_vlcWriteIndex;
}

bool RenderAPI_D3D11::MakeCurrent(bool enter)
{
    if (m_d3dctxVLC == NULL)
        return false;

    if (enter)
    {
        VlcRenderBuffer& target = m_vlcBuffers[m_vlcWriteIndex];
        if (!target.rtv)
        {
            DEBUG("[D3D11] MakeCurrent: VLC A/B buffer %d has no RTV\n", m_vlcWriteIndex);
            return false;
        }

        m_currentVlcBuffer = &target;
        m_d3dctxVLC->ClearRenderTargetView(target.rtv, blackRGBA);
    }

    return true;
}

bool RenderAPI_D3D11::SelectPlane(size_t plane, void* output)
{
    (void)output;
    if (plane != 0 || m_d3dctxVLC == NULL)
        return false;

    if (m_currentVlcBuffer && m_currentVlcBuffer->rtv)
    {
        m_d3dctxVLC->OMSetRenderTargets(1, &m_currentVlcBuffer->rtv, NULL);
    }

    return true;
}

bool RenderAPI_D3D11::Setup(const libvlc_video_setup_device_cfg_t* cfg, libvlc_video_setup_device_info_t* out)
{
    (void)cfg;
    DEBUG("Setup m_d3dctxVLC = %p this = %p \n", m_d3dctxVLC, this);

#if defined(SHOW_WATERMARK)
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> dis(0, 2);
    m_watermarkPosition = static_cast<WatermarkPosition>(dis(gen));
#endif

    if (out && m_d3dctxVLC)
    {
        out->u.d3d11.device_context = m_d3dctxVLC;
        return true;
    }
    return false;
}

void RenderAPI_D3D11::Report(libvlc_video_output_resize_cb report_size_change,
                             libvlc_video_output_mouse_move_cb report_mouse_move,
                             libvlc_video_output_mouse_press_cb report_mouse_press,
                             libvlc_video_output_mouse_release_cb report_mouse_release,
                             void* report_opaque)
{
    (void)report_mouse_move;
    (void)report_mouse_press;
    (void)report_mouse_release;

    EnterCriticalSection(&m_sizeLock);
    m_ReportSize   = report_size_change;
    m_reportOpaque = report_opaque;

    if (m_ReportSize != nullptr)
        m_ReportSize(m_reportOpaque, m_width, m_height);
    LeaveCriticalSection(&m_sizeLock);
}

void* RenderAPI_D3D11::getVideoFrame(unsigned width, unsigned height, bool* out_updated)
{
    void* result = nullptr;
    bool local_updated_status = false;

    EnterCriticalSection(&m_outputLock);

    if (IsWine())
    {
        uint8_t* uploadData = nullptr;
        unsigned currentWidth = 0;
        unsigned currentHeight = 0;

        EnterCriticalSection(&m_swLock);
        if (m_hasNewSwFrame)
        {
            m_swReadIndex = 1 - m_swWriteIndex;
            uploadData = m_swPixelBuffers[m_swReadIndex].data();
            currentWidth = m_width;
            currentHeight = m_height;
            m_hasNewSwFrame = false;
        }
        LeaveCriticalSection(&m_swLock);

        if (currentWidth > 0 && currentHeight > 0 && (m_width != width || m_height != height))
        {
            this->Update(currentWidth, currentHeight);
        }

        if (uploadData && m_d3dctxVLC && m_unityPool[0] && currentWidth > 0)
        {
            ID3D11Texture2D* tex2D = m_unityPool[0]->GetTexture2D();
            if (tex2D)
            {
                m_d3dctxVLC->UpdateSubresource(tex2D, 0, NULL, uploadData, currentWidth * 4, 0);
                m_unityPool[0]->sequence = ++m_nextFrameSequence;
                m_unityPool[0]->state    = UnitySlotState::Ready;
            }
        }
    }

    // 1. Promote any CopyInFlight slots whose GPU copy has now completed
    PollCompletedCopiesLocked();

    // 2. Keep at most 3 completed frames (recycling the oldest if > 3 are Ready)
    TrimOldReadySlotsLocked(kMinRetainedReady);

    // 3. Select the newest frame that has finished copying
    UnityTextureSlot* newestReady = nullptr;
    for (int i = 0; i < kUnityPoolSize; ++i)
    {
        UnityTextureSlot* slot = m_unityPool[i].get();
        if (slot && slot->state == UnitySlotState::Ready)
        {
            if (!newestReady || slot->sequence > newestReady->sequence)
                newestReady = slot;
        }
    }

    if (newestReady)
    {
        result = newestReady->GetUnityTexture();
        if (newestReady->sequence > m_lastConsumedSequence)
        {
            m_lastConsumedSequence = newestReady->sequence;
            m_lastPresentedSlot    = newestReady;
            local_updated_status   = true;
        }
    }
    else if (m_lastPresentedSlot)
    {
        result = m_lastPresentedSlot->GetUnityTexture();
    }

#if defined(SHOW_WATERMARK)
    bool isStopped = libvlc_unity_trial_is_stopped();
    if (isStopped && width > 0 && height > 0)
    {
        if (ensureTrialTexture(width, height) && m_trialD2DTarget && m_trialBrush && dwriteFactory)
        {
            if (!m_trialMessageDrawn)
            {
                m_trialD2DTarget->BeginDraw();
                D2D1_MATRIX_3X2_F originalTransform;
                m_trialD2DTarget->GetTransform(&originalTransform);
                m_trialD2DTarget->Clear(D2D1::ColorF(D2D1::ColorF::Black));

                const WCHAR line1[] = L"Trial session expired";
                const WCHAR line2[] = L"Purchase the pro version at https://videolabs.io/store/unity";
                UINT32 line1Length = ARRAYSIZE(line1) - 1;
                UINT32 line2Length = ARRAYSIZE(line2) - 1;

                float maxWidth = width * 0.9f;
                float line1FontSize = maxWidth / (line1Length * 0.55f);
                float line2FontSize = maxWidth / (line2Length * 0.55f);
                if (line1FontSize > 72.0f) line1FontSize = 72.0f;
                if (line2FontSize > 36.0f) line2FontSize = 36.0f;
                float lineSpacing = line1FontSize * 0.5f;

                float totalHeight = line1FontSize + lineSpacing + line2FontSize;
                float startY = (height - totalHeight) / 2.0f;

                D2D1_RECT_F line1Rect = D2D1::RectF(0, startY, (float)width, startY + line1FontSize * 1.2f);
                D2D1_RECT_F line2Rect = D2D1::RectF(0, startY + line1FontSize + lineSpacing,
                    (float)width, startY + line1FontSize + lineSpacing + line2FontSize * 1.2f);

                float centerX = width / 2.0f;
                D2D1_MATRIX_3X2_F mirror =
                    D2D1::Matrix3x2F::Translation(-centerX, 0.0f) *
                    D2D1::Matrix3x2F::Scale(-1.0f, 1.0f, D2D1::Point2F(0.0f, 0.0f)) *
                    D2D1::Matrix3x2F::Translation(centerX, 0.0f);
                m_trialD2DTarget->SetTransform(mirror * originalTransform);

                IDWriteTextFormat* line1Format = nullptr;
                IDWriteTextFormat* line2Format = nullptr;
                dwriteFactory->CreateTextFormat(L"Arial", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, line1FontSize, L"en-us", &line1Format);
                dwriteFactory->CreateTextFormat(L"Arial", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, line2FontSize, L"en-us", &line2Format);
                if (line1Format) line1Format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                if (line2Format) line2Format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);

                m_trialD2DTarget->DrawText(line1, line1Length, line1Format, line1Rect, m_trialBrush);
                m_trialD2DTarget->DrawText(line2, line2Length, line2Format, line2Rect, m_trialBrush);

                if (line1Format) line1Format->Release();
                if (line2Format) line2Format->Release();

                m_trialD2DTarget->SetTransform(originalTransform);
                m_trialD2DTarget->EndDraw();
                m_trialMessageDrawn = true;
            }

            result = (void*)m_trialTextureView;
            local_updated_status = true;
        }
    }
    else if (!isStopped && m_trialMessageDrawn)
    {
        m_trialMessageDrawn = false;
    }
#endif

    LeaveCriticalSection(&m_outputLock);

    *out_updated = local_updated_status;

    if (m_width != width || m_height != height)
    {
        EnterCriticalSection(&m_sizeLock);
        if (m_ReportSize != nullptr && (this->m_width != width || this->m_height != height))
        {
            m_ReportSize(m_reportOpaque, width, height);
        }
        LeaveCriticalSection(&m_sizeLock);
    }

    return result;
}

#if defined(SHOW_WATERMARK)
bool RenderAPI_D3D11::ensureTrialTexture(unsigned width, unsigned height)
{
    if (m_trialTexture && m_trialTextureWidth == width && m_trialTextureHeight == height)
        return true;

    releaseTrialTexture();

    if (width == 0 || height == 0)
        return false;

    ID3D11Device* d3dDevice = nullptr;
    HRESULT hr = m_d3deviceUnity->QueryInterface(&d3dDevice);
    if (FAILED(hr) || !d3dDevice)
        return false;

    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width            = width;
    texDesc.Height           = height;
    texDesc.MipLevels        = 1;
    texDesc.ArraySize        = 1;
    texDesc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage            = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    hr = d3dDevice->CreateTexture2D(&texDesc, nullptr, &m_trialTexture);
    if (FAILED(hr))
    {
        d3dDevice->Release();
        return false;
    }

    hr = d3dDevice->CreateShaderResourceView(m_trialTexture, nullptr, &m_trialTextureView);
    if (FAILED(hr))
    {
        m_trialTexture->Release();
        m_trialTexture = nullptr;
        d3dDevice->Release();
        return false;
    }

    d3dDevice->Release();

    if (d2dFactory)
    {
        IDXGISurface* dxgiSurface = nullptr;
        hr = m_trialTexture->QueryInterface(&dxgiSurface);
        if (SUCCEEDED(hr) && dxgiSurface)
        {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_R8G8B8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)
            );
            hr = d2dFactory->CreateDxgiSurfaceRenderTarget(dxgiSurface, props, &m_trialD2DTarget);
            dxgiSurface->Release();

            if (SUCCEEDED(hr) && m_trialD2DTarget)
            {
                m_trialD2DTarget->CreateSolidColorBrush(
                    D2D1::ColorF(255.0f / 255.0f, 102.0f / 255.0f, 0.0f / 255.0f, 1.0f),
                    &m_trialBrush
                );
            }
        }
    }

    m_trialTextureWidth  = width;
    m_trialTextureHeight = height;
    return true;
}

void RenderAPI_D3D11::releaseTrialTexture()
{
    if (m_trialBrush)       { m_trialBrush->Release();       m_trialBrush = nullptr; }
    if (m_trialD2DTarget)   { m_trialD2DTarget->Release();   m_trialD2DTarget = nullptr; }
    if (m_trialTextureView) { m_trialTextureView->Release(); m_trialTextureView = nullptr; }
    if (m_trialTexture)     { m_trialTexture->Release();     m_trialTexture = nullptr; }
    m_trialTextureWidth  = 0;
    m_trialTextureHeight = 0;
}
#endif

void RenderAPI_D3D11::setColorSpace(int color_space)
{
    m_linear = color_space == 1;
}

void RenderAPI_D3D11::setbitDepthFormat(int bit_depth)
{
    m_bit_depth = bit_depth;
}

// #endif // #if SUPPORT_D3D11