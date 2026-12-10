/*
 *      Copyright (C) 2011-2021 Hendrik Leppkes
 *      http://www.1f0.de
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 *  Basic concept based on VLC DXVA2 decoder, licensed under GPLv2
 */

#include "stdafx.h"
#include "dxva2dec.h"
#include "dxva2/dxva_common.h"
#include "dxva2/DXVA2SurfaceAllocator.h"
#include "moreuuids.h"
#include "Media.h"

#include <Shlwapi.h>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include <dxva2api.h>
#include <evr.h>
#include "libavcodec/dxva2.h"

extern "C"
{
    #include "libavutil/imgutils.h"
    #define FF_DXVA2_WORKAROUND_SCALING_LIST_ZIGZAG 1
    #define FF_DXVA2_WORKAROUND_INTEL_CLEARVIDEO 2
    #define FF_DXVA2_WORKAROUND_NVIDIA_HEVC_420P12 4
}

////////////////////////////////////////////////////////////////////////////////
// Constructor
////////////////////////////////////////////////////////////////////////////////

ILAVDecoder *CreateDecoderDXVA2()
{
    return new CDecDXVA2();
}

ILAVDecoder *CreateDecoderDXVA2Native()
{
    CDecDXVA2 *dec = new CDecDXVA2();
    dec->SetNativeMode(TRUE);
    return dec;
}

HRESULT VerifyD3D9Device(DWORD &dwIndex, DWORD dwDeviceId)
{
    HRESULT hr = S_OK;

    IDirect3D9 *pD3D = Direct3DCreate9(D3D_SDK_VERSION);
    if (!pD3D)
        return E_FAIL;

    D3DADAPTER_IDENTIFIER9 d3dai = {0};

    // Check the combination of adapter and device id
    hr = pD3D->GetAdapterIdentifier(dwIndex, 0, &d3dai);
    if (hr == D3D_OK && d3dai.DeviceId == dwDeviceId)
        goto done;

    // find an adapter with the specified device id
    for (UINT i = 0; i < pD3D->GetAdapterCount(); i++)
    {
        hr = pD3D->GetAdapterIdentifier(i, 0, &d3dai);
        if (hr == D3D_OK && d3dai.DeviceId == dwDeviceId)
        {
            dwIndex = i;
            goto done;
        }
    }

    // fail otherwise
    hr = E_FAIL;

done:
    SafeRelease(&pD3D);
    return hr;
}

// List of PCI Device ID of ATI cards with UVD or UVD+ decoding block.
// The IDs mask the last digit off to cover the full series
static DWORD UVDDeviceID[] = {0x9400, // R600
                              0x9440, // R700 / RV770
                              0x9450, // RV770
                              0x9460, // RV770 / RV790
                              0x94C0, // RV610
                              0x9500, // RV670
                              0x9510, // RV670 / R680
                              0x9580, // RV630
                              0x9590, // RV635
                              0x95C0, // RV620
                              0x9610, // RS780
                              0x9710, // RS880
                              0x0000};

static int IsAMDUVD(DWORD dwDeviceId)
{
    for (int i = 0; UVDDeviceID[i] != 0; i++)
    {
        if (UVDDeviceID[i] == (dwDeviceId & 0xFFF0))
            return 1;
    }
    return 0;
}

static D3DFORMAT get_dxva_surface_format(AVCodecContext *ctx)
{
    if (ctx->sw_pix_fmt == AV_PIX_FMT_YUV420P || ctx->sw_pix_fmt == AV_PIX_FMT_YUVJ420P || ctx->sw_pix_fmt == AV_PIX_FMT_NV12)
        return (D3DFORMAT)FOURCC_NV12;
    // 12-bit uses P010 as well: DXVA2 drivers (NVIDIA) only offer P010 render targets for HEVC Main12, and the
    // 16-bit MSB-aligned layout still carries all 12 bits. Asking for P016 here would let a DXVA2 Native
    // connection be negotiated as P016 before the decoder service is known, which then mismatches the P010
    // surfaces and forces a fallback to software decoding.
    else if (ctx->sw_pix_fmt == AV_PIX_FMT_YUV420P10 || ctx->sw_pix_fmt == AV_PIX_FMT_P010 ||
             ctx->sw_pix_fmt == AV_PIX_FMT_YUV420P12 || ctx->sw_pix_fmt == AV_PIX_FMT_P012)
        return (D3DFORMAT)FOURCC_P010;

    ASSERT(ctx->sw_pix_fmt == AV_PIX_FMT_NONE);
    return (D3DFORMAT)FOURCC_NV12;
}

// HEVC RExt sub-profile (eg. Main12), used to select the matching DXVA mode
static int get_dxva_codec_level(AVCodecContext *ctx)
{
    int64_t value = 0;
    if (ctx->codec_id == AV_CODEC_ID_HEVC && av_opt_get_int(ctx->priv_data, "rext_profile", 0, &value) >= 0)
        return (int)value;
    return 0;
}


////////////////////////////////////////////////////////////////////////////////
// DXVA2 decoder implementation
////////////////////////////////////////////////////////////////////////////////

CDecDXVA2::CDecDXVA2(void)
    : CDecAvcodec()
{
    ZeroMemory(&dx, sizeof(dx));
    ZeroMemory(&m_pSurfaces, sizeof(m_pSurfaces));
    ZeroMemory(&m_pRawSurface, sizeof(m_pRawSurface));
    ZeroMemory(&m_FrameQueue, sizeof(m_FrameQueue));
    ZeroMemory(&m_DXVAVideoDecoderConfig, sizeof(m_DXVAVideoDecoderConfig));
}

CDecDXVA2::~CDecDXVA2(void)
{
    DestroyDecoder(true);
    if (m_pDXVA2Allocator)
        m_pDXVA2Allocator->DecoderDestruct();
}

STDMETHODIMP CDecDXVA2::DestroyDecoder(bool bFull, bool bNoAVCodec)
{
    for (int i = 0; i < DXVA2_QUEUE_SURFACES; i++)
    {
        ReleaseFrame(&m_FrameQueue[i]);
    }

    StopReadAhead();
    DestroyDeinterlacer();
    DestroyConverter();

    m_pCallback->ReleaseAllDXVAResources();
    for (int i = 0; i < m_NumSurfaces; i++)
    {
        SafeRelease(&m_pSurfaces[i].d3d);
    }
    m_NumSurfaces = 0;

    SafeRelease(&m_pDecoder);

    if (!bNoAVCodec)
    {
        CDecAvcodec::DestroyDecoder();
    }

    if (bFull)
    {
        FreeD3DResources();
    }

    return S_OK;
}

STDMETHODIMP CDecDXVA2::FreeD3DResources()
{
    SafeRelease(&m_pDXVADecoderService);
    if (m_pD3DDevMngr && m_hDevice != INVALID_HANDLE_VALUE)
        m_pD3DDevMngr->CloseDeviceHandle(m_hDevice);
    m_hDevice = INVALID_HANDLE_VALUE;
    SafeRelease(&m_pD3DDevMngr);
    SafeRelease(&m_pD3DDev);
    SafeRelease(&m_pD3D);

    if (dx.d3dlib)
    {
        FreeLibrary(dx.d3dlib);
        dx.d3dlib = nullptr;
    }

    if (dx.dxva2lib)
    {
        FreeLibrary(dx.dxva2lib);
        dx.dxva2lib = nullptr;
    }

    return S_OK;
}

STDMETHODIMP CDecDXVA2::InitAllocator(IMemAllocator **ppAlloc)
{
    HRESULT hr = S_OK;
    if (!m_bNative)
        return E_NOTIMPL;

    m_pDXVA2Allocator = new CDXVA2SurfaceAllocator(this, &hr);
    if (!m_pDXVA2Allocator)
    {
        return E_OUTOFMEMORY;
    }
    if (FAILED(hr))
    {
        SAFE_DELETE(m_pDXVA2Allocator);
        return hr;
    }

    return m_pDXVA2Allocator->QueryInterface(__uuidof(IMemAllocator), (void **)ppAlloc);
}

STDMETHODIMP CDecDXVA2::PostConnect(IPin *pPin)
{
    HRESULT hr = S_OK;

    if (!m_bNative && m_pD3DDevMngr)
        return S_OK;

    DbgLog((LOG_TRACE, 10, L"CDecDXVA2::PostConnect()"));

    IMFGetService *pGetService = nullptr;
    hr = pPin->QueryInterface(__uuidof(IMFGetService), (void **)&pGetService);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> IMFGetService not available"));
        goto done;
    }

    // Release old D3D resources, we're about to re-init
    m_pCallback->ReleaseAllDXVAResources();
    FreeD3DResources();

    // Get the Direct3D device manager.
    hr = pGetService->GetService(MR_VIDEO_ACCELERATION_SERVICE, __uuidof(IDirect3DDeviceManager9),
                                 (void **)&m_pD3DDevMngr);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> D3D Device Manager not available"));
        goto done;
    }

    hr = SetD3DDeviceManager(m_pD3DDevMngr);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Setting D3D Device Manager failed"));
        goto done;
    }

    if (m_bNative)
    {
        if (!m_pDecoder)
        {
            // If this is the first call, re-align surfaces, as the requirements may only be known now
            m_dwSurfaceWidth = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_width);
            m_dwSurfaceHeight = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_height);
        }

        CMediaType mt = m_pCallback->GetOutputMediaType();
        if ((m_eSurfaceFormat == FOURCC_NV12 && mt.subtype != MEDIASUBTYPE_NV12) ||
            (m_eSurfaceFormat == FOURCC_P010 && mt.subtype != MEDIASUBTYPE_P010) ||
            (m_eSurfaceFormat == FOURCC_P016 && mt.subtype != MEDIASUBTYPE_P016))
        {
            DbgLog((LOG_ERROR, 10, L"-> Connection is not the appropriate pixel format for DXVA2 Native"));
            hr = E_FAIL;
            goto done;
        }
        hr = DXVA2NotifyEVR();
    }

done:
    SafeRelease(&pGetService);
    if (FAILED(hr))
    {
        FreeD3DResources();
    }
    return hr;
}

HRESULT CDecDXVA2::DXVA2NotifyEVR()
{
    HRESULT hr = S_OK;
    IMFGetService *pGetService = nullptr;
    IDirectXVideoMemoryConfiguration *pVideoConfig = nullptr;

    hr = m_pCallback->GetOutputPin()->GetConnected()->QueryInterface(&pGetService);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> IMFGetService not available"));
        goto done;
    }

    // Configure EVR for receiving DXVA2 samples
    hr = pGetService->GetService(MR_VIDEO_ACCELERATION_SERVICE, __uuidof(IDirectXVideoMemoryConfiguration),
                                 (void **)&pVideoConfig);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> IDirectXVideoMemoryConfiguration not available"));
        goto done;
    }

    // Notify the EVR about the format we're sending
    DXVA2_SurfaceType surfaceType;
    for (DWORD iTypeIndex = 0;; iTypeIndex++)
    {
        hr = pVideoConfig->GetAvailableSurfaceTypeByIndex(iTypeIndex, &surfaceType);
        if (FAILED(hr))
        {
            hr = S_OK;
            break;
        }

        if (surfaceType == DXVA2_SurfaceType_DecoderRenderTarget)
        {
            hr = pVideoConfig->SetSurfaceType(DXVA2_SurfaceType_DecoderRenderTarget);
            break;
        }
    }
done:
    SafeRelease(&pGetService);
    SafeRelease(&pVideoConfig);
    return hr;
}

STDMETHODIMP CDecDXVA2::LoadDXVA2Functions()
{
    // Load D3D9 library
    dx.d3dlib = LoadLibrary(L"d3d9.dll");
    if (dx.d3dlib == nullptr)
    {
        DbgLog((LOG_TRACE, 10, L"-> Loading d3d9.dll failed"));
        return E_FAIL;
    }

    dx.direct3DCreate9Ex = (pDirect3DCreate9Ex *)GetProcAddress(dx.d3dlib, "Direct3DCreate9Ex");

    // Load DXVA2 library
    dx.dxva2lib = LoadLibrary(L"dxva2.dll");
    if (dx.dxva2lib == nullptr)
    {
        DbgLog((LOG_TRACE, 10, L"-> Loading dxva2.dll failed"));
        return E_FAIL;
    }

    dx.createDeviceManager = (pCreateDeviceManager9 *)GetProcAddress(dx.dxva2lib, "DXVA2CreateDirect3DDeviceManager9");
    if (dx.createDeviceManager == nullptr)
    {
        DbgLog((LOG_TRACE, 10, L"-> DXVA2CreateDirect3DDeviceManager9 unavailable"));
        return E_FAIL;
    }

    return S_OK;
}

static const struct
{
    unsigned id;
    char name[32];
} vendors[] = {{VEND_ID_ATI, "ATI"}, {VEND_ID_NVIDIA, "NVIDIA"}, {VEND_ID_INTEL, "Intel"}, {0, ""}};

HRESULT CDecDXVA2::CreateD3DDeviceManager(IDirect3DDevice9 *pDevice, UINT *pReset, IDirect3DDeviceManager9 **ppManager)
{
    UINT resetToken = 0;
    IDirect3DDeviceManager9 *pD3DManager = nullptr;
    HRESULT hr = dx.createDeviceManager(&resetToken, &pD3DManager);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> DXVA2CreateDirect3DDeviceManager9 failed"));
        goto done;
    }

    hr = pD3DManager->ResetDevice(pDevice, resetToken);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> ResetDevice failed"));
        goto done;
    }

    *ppManager = pD3DManager;
    (*ppManager)->AddRef();

    *pReset = resetToken;
done:
    SafeRelease(&pD3DManager);
    return hr;
}

HRESULT CDecDXVA2::CreateDXVAVideoService(IDirect3DDeviceManager9 *pManager, IDirectXVideoDecoderService **ppService)
{
    HRESULT hr = S_OK;

    IDirectXVideoDecoderService *pService = nullptr;

    hr = pManager->OpenDeviceHandle(&m_hDevice);
    if (FAILED(hr))
    {
        m_hDevice = INVALID_HANDLE_VALUE;
        DbgLog((LOG_ERROR, 10, L"-> OpenDeviceHandle failed"));
        goto done;
    }

    hr = pManager->GetVideoService(m_hDevice, IID_IDirectXVideoDecoderService, (void **)&pService);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Acquiring VideoDecoderService failed"));
        goto done;
    }

    (*ppService) = pService;

done:
    return hr;
}

HRESULT CDecDXVA2::FindVideoServiceConversion(AVCodecID codec, int profile, int level, D3DFORMAT suggestedOutput,
                                              GUID *input, D3DFORMAT *output)
{
    HRESULT hr = S_OK;

    UINT count = 0;
    GUID *input_list = nullptr;

    /* Gather the format supported by the decoder */
    hr = m_pDXVADecoderService->GetDecoderDeviceGuids(&count, &input_list);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> GetDecoderDeviceGuids failed with hr: %X", hr));
        goto done;
    }

    DbgLog((LOG_TRACE, 10, L"-> Enumerating supported DXVA2 modes (count: %d)", count));
    for (unsigned i = 0; i < count; i++)
    {
        const GUID *g = &input_list[i];
        const dxva_mode_t *mode = get_dxva_mode_from_guid(g);
        if (mode)
        {
            DbgLog((LOG_TRACE, 10, L"  -> %S", mode->name));
        }
        else
        {
            DbgLog((LOG_TRACE, 10, L"  -> Unknown GUID (%s)", WStringFromGUID(*g).c_str()));
        }
    }

    /* Iterate over our priority list */
    for (unsigned i = 0; dxva_modes[i].name; i++)
    {
        const dxva_mode_t *mode = &dxva_modes[i];
        if (!check_dxva_mode_compatibility(mode, codec, profile, level, (suggestedOutput == FOURCC_NV12)))
            continue;

        // DXVA2 cannot pass the HEVC RExt picture parameters. NVIDIA decodes 4:2:0 12-bit with the regular
        // ones (FF_DXVA2_WORKAROUND_NVIDIA_HEVC_420P12), other vendors would produce garbage.
        if (codec == AV_CODEC_ID_HEVC && profile == AV_PROFILE_HEVC_REXT && m_dwVendorId != VEND_ID_NVIDIA)
            continue;

        BOOL supported = FALSE;
        for (const GUID *g = &input_list[0]; !supported && g < &input_list[count]; g++)
        {
            supported = IsEqualGUID(*mode->guid, *g);
        }
        if (!supported)
            continue;

        DbgLog((LOG_TRACE, 10, L"-> Trying to use '%S'", mode->name));
        UINT out_count = 0;
        D3DFORMAT *out_list = nullptr;
        hr = m_pDXVADecoderService->GetDecoderRenderTargets(*mode->guid, &out_count, &out_list);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> Retrieving render targets failed with hr: %X", hr));
            continue;
        }

        BOOL matchingFormat = FALSE;
        D3DFORMAT format = D3DFMT_UNKNOWN;
        DbgLog((LOG_TRACE, 10, L"-> Enumerating render targets (count: %d)", out_count));
        for (unsigned j = 0; j < out_count; j++)
        {
            const D3DFORMAT f = out_list[j];
            DbgLog((LOG_TRACE, 10, L"  -> %d is supported (%4.4S)", f, (const char *)&f));
            if (suggestedOutput == f)
            {
                matchingFormat = TRUE;
                format = f;
            }
            // high bitdepth formats share the same memory layout, some decoders only offer one of them
            // (eg. NVIDIA only offers P010 for HEVC Main12)
            else if (!matchingFormat && ((suggestedOutput == FOURCC_P010 && f == FOURCC_P016) ||
                                         (suggestedOutput == FOURCC_P016 && f == FOURCC_P010)))
            {
                matchingFormat = TRUE;
                format = f;
            }
        }
        if (matchingFormat)
        {
            DbgLog((LOG_TRACE, 10, L"-> Found matching output format, finished setup with render target %d (%4.4S)", format, (const char *)&format));
            *input = *mode->guid;
            *output = format;

            SAFE_CO_FREE(out_list);
            SAFE_CO_FREE(input_list);

            return S_OK;
        }

        SAFE_CO_FREE(out_list);
    }

done:
    SAFE_CO_FREE(input_list);
    return E_FAIL;
}

HRESULT CDecDXVA2::InitD3DAdapterIdentifier(UINT lAdapter)
{
    ASSERT(m_pD3D);

    D3DADAPTER_IDENTIFIER9 d3dai = {0};
    HRESULT hr = m_pD3D->GetAdapterIdentifier(lAdapter, 0, &d3dai);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> Querying of adapter identifier %d failed with hr: %X", lAdapter, hr));
        return E_FAIL;
    }

    const char *vendor = "Unknown";
    for (int i = 0; vendors[i].id != 0; i++)
    {
        if (vendors[i].id == d3dai.VendorId)
        {
            vendor = vendors[i].name;
            break;
        }
    }

    DbgLog((LOG_TRACE, 10, L"-> Running on adapter %d, %S, vendor 0x%04X(%S), device 0x%04X", lAdapter,
            d3dai.Description, d3dai.VendorId, vendor, d3dai.DeviceId));
    m_dwVendorId = d3dai.VendorId;
    m_dwDeviceId = d3dai.DeviceId;

    return S_OK;
}

/**
 * This function is only called in non-native mode
 * Its responsibility is to initialize D3D, create a device and a device manager
 * and call SetD3DDeviceManager with it.
 */
HRESULT CDecDXVA2::InitD3D(UINT lAdapter)
{
    HRESULT hr = S_OK;

    m_pD3D = Direct3DCreate9(D3D_SDK_VERSION);
    if (!m_pD3D)
    {
        DbgLog((LOG_ERROR, 10, L"-> Failed to acquire IDirect3D9"));
        return E_FAIL;
    }

    // populate the adapter identifier values
    hr = InitD3DAdapterIdentifier(lAdapter);

    // if the requested adapter failed, try again
    if (FAILED(hr) && lAdapter != D3DADAPTER_DEFAULT)
    {
        lAdapter = D3DADAPTER_DEFAULT;
        hr = InitD3DAdapterIdentifier(lAdapter);
    }

    if (FAILED(hr))
    {
        return hr;
    }

    D3DPRESENT_PARAMETERS d3dpp = {0};
    D3DDISPLAYMODE d3ddm = {0};

    m_pD3D->GetAdapterDisplayMode(lAdapter, &d3ddm);

    d3dpp.Windowed = TRUE;
    d3dpp.BackBufferWidth = 640;
    d3dpp.BackBufferHeight = 480;
    d3dpp.BackBufferCount = 0;
    d3dpp.BackBufferFormat = d3ddm.Format;
    d3dpp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    d3dpp.Flags = D3DPRESENTFLAG_VIDEO;

    hr = m_pD3D->CreateDevice(lAdapter, D3DDEVTYPE_HAL, GetShellWindow(),
                              D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED | D3DCREATE_FPU_PRESERVE,
                              &d3dpp, &m_pD3DDev);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> Creation of device failed with hr: %X", hr));
        return E_FAIL;
    }

    return S_OK;
}

HRESULT CDecDXVA2::InitD3DEx(UINT lAdapter)
{
    HRESULT hr = S_OK;

    if (dx.direct3DCreate9Ex == nullptr)
    {
        DbgLog((LOG_ERROR, 10, L"-> Direct3DCreate9Ex not available"));
        return E_NOINTERFACE;
    }

    IDirect3D9Ex *pD3D9Ex = nullptr;
    hr = dx.direct3DCreate9Ex(D3D_SDK_VERSION, &pD3D9Ex);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Failed to acquire IDirect3D9Ex"));
        return E_NOINTERFACE;
    }
    m_pD3D = dynamic_cast<IDirect3D9 *>(pD3D9Ex);

    // populate the adapter identifier values
    hr = InitD3DAdapterIdentifier(lAdapter);

    // if the requested adapter failed, try again
    if (FAILED(hr) && lAdapter != D3DADAPTER_DEFAULT)
    {
        lAdapter = D3DADAPTER_DEFAULT;
        hr = InitD3DAdapterIdentifier(lAdapter);
    }

    if (FAILED(hr))
    {
        SafeRelease(&m_pD3D);
        return hr;
    }

    D3DPRESENT_PARAMETERS d3dpp = {0};
    D3DDISPLAYMODEEX d3ddm = {0};
    d3ddm.Size = sizeof(D3DDISPLAYMODEEX);

    pD3D9Ex->GetAdapterDisplayModeEx(lAdapter, &d3ddm, NULL);

    d3dpp.Windowed = TRUE;
    d3dpp.BackBufferWidth = 640;
    d3dpp.BackBufferHeight = 480;
    d3dpp.BackBufferCount = 0;
    d3dpp.BackBufferFormat = d3ddm.Format;
    d3dpp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    d3dpp.Flags = D3DPRESENTFLAG_VIDEO;

    IDirect3DDevice9Ex *pD3D9DeviceEx = nullptr;
    hr = pD3D9Ex->CreateDeviceEx(lAdapter, D3DDEVTYPE_HAL, GetShellWindow(),
                                 D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED | D3DCREATE_FPU_PRESERVE,
                                 &d3dpp, NULL, &pD3D9DeviceEx);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> Creation of device failed with hr: %X", hr));
        SafeRelease(&m_pD3D);
        return E_FAIL;
    }
    m_pD3DDev = dynamic_cast<IDirect3DDevice9 *>(pD3D9DeviceEx);

    return S_OK;
}

HRESULT CDecDXVA2::RetrieveVendorId(IDirect3DDeviceManager9 *pDevManager)
{
    HANDLE hDevice = 0;
    IDirect3D9 *pD3D = nullptr;
    IDirect3DDevice9 *pDevice = nullptr;

    HRESULT hr = pDevManager->OpenDeviceHandle(&hDevice);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> Failed to open device handle with hr: %X", hr));
        goto done;
    }

    hr = pDevManager->LockDevice(hDevice, &pDevice, TRUE);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> Failed to lock device with hr: %X", hr));
        goto done;
    }

    hr = pDevice->GetDirect3D(&pD3D);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> Failed to get D3D object hr: %X", hr));
        goto done;
    }

    D3DDEVICE_CREATION_PARAMETERS devParams;
    hr = pDevice->GetCreationParameters(&devParams);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> Failed to get device creation params hr: %X", hr));
        goto done;
    }

    D3DADAPTER_IDENTIFIER9 adIdentifier;
    hr = pD3D->GetAdapterIdentifier(devParams.AdapterOrdinal, 0, &adIdentifier);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> Failed to get adapter identified hr: %X", hr));
        goto done;
    }

    m_dwVendorId = adIdentifier.VendorId;
    m_dwDeviceId = adIdentifier.DeviceId;
    memcpy(m_cDeviceName, adIdentifier.Description, sizeof(m_cDeviceName));

done:
    SafeRelease(&pD3D);
    SafeRelease(&pDevice);
    if (hDevice && hDevice != INVALID_HANDLE_VALUE)
    {
        pDevManager->UnlockDevice(hDevice, FALSE);
        pDevManager->CloseDeviceHandle(hDevice);
    }
    return hr;
}

HRESULT CDecDXVA2::CheckHWCompatConditions(GUID decoderGuid)
{
    if (m_dwSurfaceWidth == 0 || m_dwSurfaceHeight == 0)
        return E_UNEXPECTED;

    int width_mbs = m_dwSurfaceWidth / 16;
    int height_mbs = m_dwSurfaceHeight / 16;
    int max_ref_frames_dpb41 = min(11, 32768 / (width_mbs * height_mbs));
    if (m_dwVendorId == VEND_ID_ATI)
    {
        if (IsAMDUVD(m_dwDeviceId))
        {
            if (m_pAVCtx->codec_id == AV_CODEC_ID_H264 && m_pAVCtx->refs > max_ref_frames_dpb41)
            {
                DbgLog((LOG_TRACE, 10, L"-> Too many reference frames for AMD UVD/UVD+ H.264 decoder"));
                return E_FAIL;
            }
            else if ((m_pAVCtx->codec_id == AV_CODEC_ID_VC1 || m_pAVCtx->codec_id == AV_CODEC_ID_MPEG2VIDEO) &&
                     (m_dwSurfaceWidth > 1920 || m_dwSurfaceHeight > 1200))
            {
                DbgLog((LOG_TRACE, 10, L"-> VC-1 Resolutions above FullHD are not supported by the UVD/UVD+ decoder"));
                return E_FAIL;
            }
            else if (m_pAVCtx->codec_id == AV_CODEC_ID_WMV3)
            {
                DbgLog((LOG_TRACE, 10, L"-> AMD UVD/UVD+ is currently not compatible with WMV3"));
                return E_FAIL;
            }
        }
    }
    else if (m_dwVendorId == VEND_ID_INTEL)
    {
        if (decoderGuid == DXVADDI_Intel_ModeH264_E && m_pAVCtx->codec_id == AV_CODEC_ID_H264 &&
            m_pAVCtx->refs > max_ref_frames_dpb41)
        {
            DbgLog((LOG_TRACE, 10, L"-> Too many reference frames for Intel H.264 decoder implementation"));
            return E_FAIL;
        }
    }
    return S_OK;
}

/**
 * Called from both native and non-native mode
 * Initialize all the common DXVA2 interfaces and device handles
 */
HRESULT CDecDXVA2::SetD3DDeviceManager(IDirect3DDeviceManager9 *pDevManager)
{
    HRESULT hr = S_OK;
    ASSERT(pDevManager);

    m_pD3DDevMngr = pDevManager;

    RetrieveVendorId(pDevManager);

    // This should really be null here, but since we're overwriting it, make sure its actually released
    SafeRelease(&m_pDXVADecoderService);

    hr = CreateDXVAVideoService(m_pD3DDevMngr, &m_pDXVADecoderService);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> Creation of DXVA2 Decoder Service failed with hr: %X", hr));
        goto done;
    }

    // If the decoder was initialized already, check if we can use this device
    if (m_pAVCtx)
    {
        DbgLog((LOG_TRACE, 10, L"-> Checking hardware for format support..."));

        GUID input = GUID_NULL;
        D3DFORMAT output;
        hr = FindVideoServiceConversion(m_pAVCtx->codec_id, m_pAVCtx->profile, get_dxva_codec_level(m_pAVCtx), get_dxva_surface_format(m_pAVCtx), &input, &output);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> No decoder device available that can decode codec '%S' to a matching output",
                    avcodec_get_name(m_pAVCtx->codec_id)));
            goto done;
        }

        m_eSurfaceFormat = output;

        if (FAILED(CheckHWCompatConditions(input)))
        {
            hr = E_FAIL;
            goto done;
        }

        DXVA2_VideoDesc desc;
        ZeroMemory(&desc, sizeof(desc));
        desc.SampleWidth = m_dwSurfaceWidth;
        desc.SampleHeight = m_dwSurfaceHeight;
        desc.Format = output;

        DXVA2_ConfigPictureDecode config;
        hr = FindDecoderConfiguration(input, &desc, &config);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> No decoder configuration available for codec '%S'",
                    avcodec_get_name(m_pAVCtx->codec_id)));
            goto done;
        }

        LPDIRECT3DSURFACE9 pSurfaces[DXVA2_MAX_SURFACES] = {0};
        UINT numSurfaces = max(config.ConfigMinRenderTargetBuffCount, 1);
        hr = m_pDXVADecoderService->CreateSurface(m_dwSurfaceWidth, m_dwSurfaceHeight, numSurfaces, output,
                                                  D3DPOOL_DEFAULT, 0, DXVA2_VideoDecoderRenderTarget, pSurfaces,
                                                  nullptr);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> Creation of surfaces failed with hr: %X", hr));
            goto done;
        }

        IDirectXVideoDecoder *decoder = nullptr;
        hr = m_pDXVADecoderService->CreateVideoDecoder(input, &desc, &config, pSurfaces, numSurfaces, &decoder);

        // Release resources, decoder and surfaces
        SafeRelease(&decoder);
        int i = DXVA2_MAX_SURFACES;
        while (i > 0)
        {
            SafeRelease(&pSurfaces[--i]);
        }

        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> Creation of decoder failed with hr: %X", hr));
            goto done;
        }
    }

done:
    return hr;
}

// ILAVDecoder
STDMETHODIMP CDecDXVA2::Init()
{
    DbgLog((LOG_TRACE, 10, L"CDecDXVA2::Init(): Trying to open DXVA2 decoder"));
    HRESULT hr = S_OK;

    // Initialize all D3D interfaces in non-native mode
    if (!m_bNative)
    {
        // load DLLs and functions
        if (FAILED(hr = LoadDXVA2Functions()))
        {
            DbgLog((LOG_ERROR, 10, L"-> Failed to load DXVA2 DLL functions"));
            return E_FAIL;
        }

        // determin the adapter the user requested
        UINT lAdapter = m_pSettings->GetHWAccelDeviceIndex(HWAccel_DXVA2CopyBack, nullptr);
        if (lAdapter == LAVHWACCEL_DEVICE_DEFAULT)
            lAdapter = D3DADAPTER_DEFAULT;

        DWORD dwDeviceIndex = m_pCallback->GetGPUDeviceIndex();
        if (dwDeviceIndex != DWORD_MAX)
        {
            lAdapter = (UINT)dwDeviceIndex;
        }

        // initialize D3D
        hr = InitD3DEx(lAdapter);
        if (hr == E_NOINTERFACE)
        {
            // D3D9Ex failed, try plain D3D
            hr = InitD3D(lAdapter);
        }

        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> D3D Initialization failed with hr: %X", hr));
            return hr;
        }

        // create device manager for the device
        hr = CreateD3DDeviceManager(m_pD3DDev, &m_pD3DResetToken, &m_pD3DDevMngr);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> Creation of Device manager failed with hr: %X", hr));
            return E_FAIL;
        }

        // set it as the active device manager
        hr = SetD3DDeviceManager(m_pD3DDevMngr);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> SetD3DDeviceManager failed with hr: %X", hr));
            return E_FAIL;
        }
    }

    // Init the ffmpeg parts
    // This is our main software decoder, unable to fail!
    CDecAvcodec::Init();

    return S_OK;
}

STDMETHODIMP CDecDXVA2::InitDecoder(AVCodecID codec, const CMediaType *pmt, const MediaSideDataFFMpeg *pSideData)
{
    HRESULT hr = S_OK;
    DbgLog((LOG_TRACE, 10, L"CDecDXVA2::InitDecoder(): Initializing DXVA2 decoder"));

    // Hack-ish check to avoid re-creating the full decoder when only the aspect ratio changes.
    // Re-creating the DXVA2 decoder can lead to issues like missing frames or a several second delay
    if (m_pDecoder)
    {
        CMediaType mediaTypeCheck = m_MediaType;
        if (mediaTypeCheck.formattype == FORMAT_VideoInfo2 && pmt->formattype == FORMAT_VideoInfo2)
        {
            VIDEOINFOHEADER2 *vih2Old = (VIDEOINFOHEADER2 *)mediaTypeCheck.Format();
            VIDEOINFOHEADER2 *vih2New = (VIDEOINFOHEADER2 *)pmt->Format();

            vih2Old->dwPictAspectRatioX = vih2New->dwPictAspectRatioX;
            vih2Old->dwPictAspectRatioY = vih2New->dwPictAspectRatioY;

            if (mediaTypeCheck == *pmt)
            {
                DbgLog((LOG_TRACE, 10, L"-> Skipping re-init because media type is unchanged."));
                m_MediaType = *pmt;

                // flush the decoder so we can resume decoding properly (before a re-init, EndOfStream would be called,
                // making this necessary)
                avcodec_flush_buffers(m_pAVCtx);
                return S_OK;
            }
        }
    }

    DestroyDecoder(false);

    m_DisplayDelay = DXVA2_QUEUE_SURFACES;

    // Intel GPUs don't like the display and performance goes way down, so disable it.
    if (m_dwVendorId == VEND_ID_INTEL)
        m_DisplayDelay = 0;

    // Reduce display delay for DVD decoding for lower decode latency
    if (m_pCallback->GetDecodeFlags() & LAV_VIDEO_DEC_FLAG_DVD)
        m_DisplayDelay /= 2;

    m_bFailHWDecode = FALSE;

    DbgLog((LOG_TRACE, 10, L"-> Creation of DXVA2 decoder successful, initializing ffmpeg"));
    hr = CDecAvcodec::InitDecoder(codec, pmt, pSideData);
    if (FAILED(hr))
    {
        return hr;
    }

    if (check_dxva_codec_profile(m_pAVCtx, AV_PIX_FMT_DXVA2_VLD))
    {
        DbgLog((LOG_TRACE, 10, L"-> Incompatible profile detected, falling back to software decoding"));
        return E_FAIL;
    }

    // If we have a DXVA Decoder, check if its capable
    // If we don't have one yet, it may be handed to us later, and compat is checked at that point
    GUID input = GUID_NULL;
    D3DFORMAT output = D3DFMT_UNKNOWN;
    if (m_pDXVADecoderService)
    {
        hr = FindVideoServiceConversion(codec, m_pAVCtx->profile, get_dxva_codec_level(m_pAVCtx), get_dxva_surface_format(m_pAVCtx), &input, &output);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> No decoder device available that can decode codec '%S' to a matching output",
                    avcodec_get_name(codec)));
            return E_FAIL;
        }
    }
    else
    {
        output = get_dxva_surface_format(m_pAVCtx);
    }

    m_dwSurfaceWidth = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_width);
    m_dwSurfaceHeight = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_height);
    m_eSurfaceFormat = output;
    m_DecoderPixelFormat = m_pAVCtx->sw_pix_fmt;

    if (FAILED(CheckHWCompatConditions(input)))
    {
        return E_FAIL;
    }

    m_MediaType = *pmt;

    return S_OK;
}

STDMETHODIMP_(long) CDecDXVA2::GetBufferCount(long *pMaxBuffers)
{
    long buffers = 0;

    // Native decoding should use 16 buffers to enable seamless codec changes
    if (m_bNative)
        buffers = 16;
    else
    {
        // Buffers based on max ref frames
        if (m_nCodecId == AV_CODEC_ID_H264 || m_nCodecId == AV_CODEC_ID_HEVC)
            buffers = 16;
        else if (m_nCodecId == AV_CODEC_ID_VP9 || m_nCodecId == AV_CODEC_ID_AV1)
            buffers = 8;
        else
            buffers = 2;
    }

    // 4 extra buffers for handling and safety
    buffers += 4;

    if (!m_bNative)
    {
        buffers += m_DisplayDelay;

        // the deinterlacer keeps its reference frames
        if (IsHWDeintEnabled())
            buffers += DXVA2_DEINT_PAST_FRAMES;
    }
    if (m_pCallback->GetDecodeFlags() & LAV_VIDEO_DEC_FLAG_DVD)
    {
        buffers += 4;
    }

    if (pMaxBuffers)
    {
        // cap at 127, because it needs to fit into the 7-bit DXVA structs
        *pMaxBuffers = 127;

        // VC-1 and VP9 decoding has stricter requirements (decoding flickers otherwise)
        if (m_nCodecId == AV_CODEC_ID_VC1 || m_nCodecId == AV_CODEC_ID_VP9 || m_nCodecId == AV_CODEC_ID_AV1)
            *pMaxBuffers = 32;
    }

    return buffers;
}

HRESULT CDecDXVA2::FindDecoderConfiguration(const GUID &input, const DXVA2_VideoDesc *pDesc,
                                            DXVA2_ConfigPictureDecode *pConfig)
{
    CheckPointer(pConfig, E_INVALIDARG);
    CheckPointer(pDesc, E_INVALIDARG);
    HRESULT hr = S_OK;
    UINT cfg_count = 0;
    DXVA2_ConfigPictureDecode *cfg_list = nullptr;
    hr = m_pDXVADecoderService->GetDecoderConfigurations(input, pDesc, nullptr, &cfg_count, &cfg_list);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> GetDecoderConfigurations failed with hr: %X", hr));
        return E_FAIL;
    }

    DbgLog((LOG_TRACE, 10, L"-> We got %d decoder configurations", cfg_count));
    int best_score = -1;
    DXVA2_ConfigPictureDecode best_cfg;
    for (unsigned i = 0; i < cfg_count; i++)
    {
        DXVA2_ConfigPictureDecode *cfg = &cfg_list[i];

        DbgLog((LOG_ERROR, 10, "-> Configuration Record %d: ConfigBitstreamRaw = %d", i, cfg->ConfigBitstreamRaw));

        int score;
        if (cfg->ConfigBitstreamRaw == 1)
            score = 1;
        else if (m_pAVCtx->codec_id == AV_CODEC_ID_H264 && cfg->ConfigBitstreamRaw == 2)
            score = 2;
        else if (m_pAVCtx->codec_id == AV_CODEC_ID_VP9) // hack for broken AMD drivers
            score = 0;
        else
            continue;
        if (IsEqualGUID(cfg->guidConfigBitstreamEncryption, DXVA2_NoEncrypt))
            score += 16;
        if (score > best_score)
        {
            best_score = score;
            best_cfg = *cfg;
        }
    }
    SAFE_CO_FREE(cfg_list);
    if (best_score < 0)
    {
        DbgLog((LOG_TRACE, 10, L"-> No matching configuration available"));
        return E_FAIL;
    }

    *pConfig = best_cfg;
    return S_OK;
}

HRESULT CDecDXVA2::CreateDXVA2Decoder(int nSurfaces, IDirect3DSurface9 **ppSurfaces)
{
    DbgLog((LOG_TRACE, 10, L"-> CDecDXVA2::CreateDXVA2Decoder"));
    HRESULT hr = S_OK;
    LPDIRECT3DSURFACE9 pSurfaces[DXVA2_MAX_SURFACES];

    if (!m_pDXVADecoderService)
        return E_FAIL;

    DestroyDecoder(false, true);
    m_bDeintFailed = FALSE;
    m_bConvertFailed = FALSE;

    GUID input = GUID_NULL;
    D3DFORMAT output;
    FindVideoServiceConversion(m_pAVCtx->codec_id, m_pAVCtx->profile, get_dxva_codec_level(m_pAVCtx), get_dxva_surface_format(m_pAVCtx), &input, &output);

    if (!nSurfaces)
    {
        m_dwSurfaceWidth = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_width);
        m_dwSurfaceHeight = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_height);
        m_eSurfaceFormat = output;
        m_DecoderPixelFormat = m_pAVCtx->sw_pix_fmt;

        m_NumSurfaces = GetBufferCount();
        hr = m_pDXVADecoderService->CreateSurface(m_dwSurfaceWidth, m_dwSurfaceHeight, m_NumSurfaces - 1, output,
                                                  D3DPOOL_DEFAULT, 0, DXVA2_VideoDecoderRenderTarget, pSurfaces,
                                                  nullptr);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"-> Creation of surfaces failed with hr: %X", hr));
            m_NumSurfaces = 0;
            return E_FAIL;
        }
        ppSurfaces = pSurfaces;
    }
    else
    {
        m_NumSurfaces = nSurfaces;
        for (int i = 0; i < m_NumSurfaces; i++)
        {
            ppSurfaces[i]->AddRef();
        }
    }

    if (m_NumSurfaces <= 0)
    {
        DbgLog((LOG_TRACE, 10, L"-> No surfaces? No good!"));
        return E_FAIL;
    }

    // get the device, for ColorFill() to init the surfaces in black
    IDirect3DDevice9 *pDev = nullptr;
    ppSurfaces[0]->GetDevice(&pDev);

    for (int i = 0; i < m_NumSurfaces; i++)
    {
        m_pSurfaces[i].index = i;
        m_pSurfaces[i].d3d = ppSurfaces[i];
        m_pSurfaces[i].age = UINT64_MAX;
        m_pSurfaces[i].used = false;

        // fill the surface in black, to avoid the "green screen" in case the first frame fails to decode.
        if (pDev)
            pDev->ColorFill(ppSurfaces[i], NULL, D3DCOLOR_XYUV(0, 128, 128));
    }

    // and done with the device
    SafeRelease(&pDev);

    DbgLog((LOG_TRACE, 10, L"-> Successfully created %d surfaces (%dx%d)", m_NumSurfaces, m_dwSurfaceWidth,
            m_dwSurfaceHeight));

    DXVA2_VideoDesc desc;
    ZeroMemory(&desc, sizeof(desc));
    desc.SampleWidth = m_dwSurfaceWidth;
    desc.SampleHeight = m_dwSurfaceHeight;
    desc.Format = output;

    hr = FindDecoderConfiguration(input, &desc, &m_DXVAVideoDecoderConfig);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> FindDecoderConfiguration failed with hr: %X", hr));
        return hr;
    }

    IDirectXVideoDecoder *decoder = nullptr;
    hr = m_pDXVADecoderService->CreateVideoDecoder(input, &desc, &m_DXVAVideoDecoderConfig, ppSurfaces, m_NumSurfaces,
                                                   &decoder);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"-> CreateVideoDecoder failed with hr: %X", hr));
        return E_FAIL;
    }
    m_pDecoder = decoder;
    m_guidDecoderDevice = input;

    /* fill hwaccel_context */
    FillHWContext((dxva_context *)m_pAVCtx->hwaccel_context);

    memset(m_pRawSurface, 0, sizeof(m_pRawSurface));
    for (int i = 0; i < m_NumSurfaces; i++)
    {
        m_pRawSurface[i] = m_pSurfaces[i].d3d;
    }

    return S_OK;
}

HRESULT CDecDXVA2::FillHWContext(dxva_context *ctx)
{
    ctx->cfg = &m_DXVAVideoDecoderConfig;
    ctx->decoder = m_pDecoder;
    ctx->surface = m_pRawSurface;
    ctx->surface_count = m_NumSurfaces;

    if (m_dwVendorId == VEND_ID_INTEL && m_guidDecoderDevice == DXVADDI_Intel_ModeH264_E)
        ctx->workaround = FF_DXVA2_WORKAROUND_INTEL_CLEARVIDEO;
    else if (m_dwVendorId == VEND_ID_ATI && IsAMDUVD(m_dwDeviceId))
        ctx->workaround = FF_DXVA2_WORKAROUND_SCALING_LIST_ZIGZAG;
    else if (m_dwVendorId == VEND_ID_NVIDIA)
        ctx->workaround = FF_DXVA2_WORKAROUND_NVIDIA_HEVC_420P12;
    else
        ctx->workaround = 0;

    return S_OK;
}

enum AVPixelFormat CDecDXVA2::get_dxva2_format(struct AVCodecContext *c, const enum AVPixelFormat *pix_fmts)
{
    CDecDXVA2 *pDec = (CDecDXVA2 *)c->opaque;
    const enum AVPixelFormat *p;
    for (p = pix_fmts; *p != -1; p++)
    {
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(*p);

        if (!desc || !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
            break;

        if (*p == AV_PIX_FMT_DXVA2_VLD)
        {
            HRESULT hr = pDec->ReInitDXVA2Decoder(c);
            if (FAILED(hr))
            {
                pDec->m_bFailHWDecode = TRUE;
                continue;
            }
            else
            {
                break;
            }
        }
    }
    return *p;
}

typedef struct SurfaceWrapper
{
    LPDIRECT3DSURFACE9 surface;
    IMediaSample *sample;
    CDecDXVA2 *pDec;
    IDirectXVideoDecoder *pDXDecoder;
} SurfaceWrapper;

void CDecDXVA2::free_dxva2_buffer(void *opaque, uint8_t *data)
{
    SurfaceWrapper *sw = (SurfaceWrapper *)opaque;
    CDecDXVA2 *pDec = sw->pDec;

    LPDIRECT3DSURFACE9 pSurface = sw->surface;
    for (int i = 0; i < pDec->m_NumSurfaces; i++)
    {
        if (pDec->m_pSurfaces[i].d3d == pSurface)
        {
            pDec->m_pSurfaces[i].used = false;
            break;
        }
    }
    SafeRelease(&pSurface);
    SafeRelease(&sw->pDXDecoder);
    SafeRelease(&sw->sample);
    delete sw;
}

HRESULT CDecDXVA2::ReInitDXVA2Decoder(AVCodecContext *c)
{
    HRESULT hr = S_OK;

    // Don't allow decoder creation during first init
    if (m_bInInit)
        return S_FALSE;

    if (!m_pDecoder || dxva_align_dimensions(c->codec_id, c->coded_width) != m_dwSurfaceWidth ||
        dxva_align_dimensions(c->codec_id, c->coded_height) != m_dwSurfaceHeight ||
        m_DecoderPixelFormat != c->sw_pix_fmt)
    {
        DbgLog((LOG_TRACE, 10, L"No DXVA2 Decoder or image dimensions changed -> Re-Allocating resources"));
        if (!m_pDecoder && m_bNative && !m_pDXVA2Allocator)
        {
            ASSERT(0);
            hr = E_FAIL;
        }
        else if (m_bNative)
        {
            // shortcut to update only the Decoder Pixel Format if needed
            if (m_pDecoder && m_DecoderPixelFormat == AV_PIX_FMT_NONE && m_DecoderPixelFormat != c->sw_pix_fmt)
            {
                GUID input;
                D3DFORMAT output;
                FindVideoServiceConversion(c->codec_id, c->profile, get_dxva_codec_level(c), get_dxva_surface_format(m_pAVCtx), &input, &output);

                if (output == m_eSurfaceFormat)
                {
                    m_DecoderPixelFormat = c->sw_pix_fmt;
                    return ReInitDXVA2Decoder(c);
                }
            }

            avcodec_flush_buffers(c);

            m_dwSurfaceWidth = dxva_align_dimensions(c->codec_id, c->coded_width);
            m_dwSurfaceHeight = dxva_align_dimensions(c->codec_id, c->coded_height);
            m_DecoderPixelFormat = c->sw_pix_fmt;

            GUID input;
            FindVideoServiceConversion(c->codec_id, c->profile, get_dxva_codec_level(c), get_dxva_surface_format(m_pAVCtx), &input, &m_eSurfaceFormat);

            // Re-Commit the allocator (creates surfaces and new decoder)
            hr = m_pDXVA2Allocator->Decommit();
            if (m_pDXVA2Allocator->DecommitInProgress())
            {
                DbgLog((LOG_TRACE, 10, L"WARNING! DXVA2 Allocator is still busy, trying to flush downstream"));
                m_pCallback->ReleaseAllDXVAResources();
                m_pCallback->GetOutputPin()->GetConnected()->BeginFlush();
                m_pCallback->GetOutputPin()->GetConnected()->EndFlush();
                if (m_pDXVA2Allocator->DecommitInProgress())
                {
                    DbgLog(
                        (LOG_TRACE, 10, L"WARNING! Flush had no effect, decommit of the allocator still not complete"));
                }
                else
                {
                    DbgLog((LOG_TRACE, 10, L"Flush was successful, decommit completed!"));
                }
            }
            hr = m_pDXVA2Allocator->Commit();
        }
        else if (!m_bNative)
        {
            FlushDisplayQueue(TRUE);
            hr = CreateDXVA2Decoder();
        }
    }

    return hr;
}

int CDecDXVA2::get_dxva2_buffer(struct AVCodecContext *c, AVFrame *pic, int flags)
{
    CDecDXVA2 *pDec = (CDecDXVA2 *)c->opaque;
    IMediaSample *pSample = nullptr;

    HRESULT hr = S_OK;

    if (pic->format != AV_PIX_FMT_DXVA2_VLD || (c->codec_id == AV_CODEC_ID_H264 && !H264_CHECK_PROFILE(c->profile)) ||
        (c->codec_id == AV_CODEC_ID_HEVC && !HEVC_CHECK_PROFILE(c->profile) &&
         !(c->profile == AV_PROFILE_HEVC_REXT && c->sw_pix_fmt == AV_PIX_FMT_YUV420P12)) ||
        (c->codec_id == AV_CODEC_ID_VP9 && !VP9_CHECK_PROFILE(c->profile)))
    {
        DbgLog((LOG_ERROR, 10, L"DXVA2 buffer request, but not dxva2 pixfmt or unsupported profile"));
        pDec->m_bFailHWDecode = TRUE;
        return -1;
    }

    hr = pDec->ReInitDXVA2Decoder(c);
    if (FAILED(hr))
    {
        pDec->m_bFailHWDecode = TRUE;
        return -1;
    }

    if (FAILED(pDec->m_pD3DDevMngr->TestDevice(pDec->m_hDevice)))
    {
        DbgLog((LOG_ERROR, 10, L"Device Lost"));
    }

    int i;
    if (pDec->m_bNative)
    {
        if (!pDec->m_pDXVA2Allocator)
            return -1;

        hr = pDec->m_pDXVA2Allocator->GetBuffer(&pSample, nullptr, nullptr, 0);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"DXVA2Allocator returned error, hr: 0x%x", hr));
            return -1;
        }

        ILAVDXVA2Sample *pLavDXVA2 = nullptr;
        hr = pSample->QueryInterface(&pLavDXVA2);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"Sample is no LAV DXVA2 sample?????"));
            SafeRelease(&pSample);
            return -1;
        }
        i = pLavDXVA2->GetDXSurfaceId();
        SafeRelease(&pLavDXVA2);
    }
    else
    {
        int old, old_unused;
        for (i = 0, old = 0, old_unused = -1; i < pDec->m_NumSurfaces; i++)
        {
            d3d_surface_t *surface = &pDec->m_pSurfaces[i];
            if (!surface->used && (old_unused == -1 || surface->age < pDec->m_pSurfaces[old_unused].age))
                old_unused = i;
            if (surface->age < pDec->m_pSurfaces[old].age)
                old = i;
        }
        if (old_unused == -1)
        {
            DbgLog((LOG_TRACE, 10, L"No free surface, using oldest"));
            i = old;
        }
        else
        {
            i = old_unused;
        }
    }

    LPDIRECT3DSURFACE9 pSurface = pDec->m_pSurfaces[i].d3d;
    if (!pSurface)
    {
        DbgLog((LOG_ERROR, 10, L"There is a sample, but no D3D Surace? WTF?"));
        SafeRelease(&pSample);
        return -1;
    }

    pDec->m_pSurfaces[i].age = pDec->m_CurrentSurfaceAge++;
    pDec->m_pSurfaces[i].used = true;

    memset(pic->data, 0, sizeof(pic->data));
    memset(pic->linesize, 0, sizeof(pic->linesize));
    memset(pic->buf, 0, sizeof(pic->buf));

    pic->data[0] = pic->data[3] = (uint8_t *)pSurface;
    pic->data[4] = (uint8_t *)pSample;

    SurfaceWrapper *surfaceWrapper = new SurfaceWrapper();
    surfaceWrapper->pDec = pDec;
    surfaceWrapper->sample = pSample;
    surfaceWrapper->surface = pSurface;
    surfaceWrapper->surface->AddRef();
    surfaceWrapper->pDXDecoder = pDec->m_pDecoder;
    surfaceWrapper->pDXDecoder->AddRef();

    pic->buf[0] = av_buffer_create(nullptr, 0, free_dxva2_buffer, surfaceWrapper, 0);

    return 0;
}

HRESULT CDecDXVA2::AdditionaDecoderInit()
{
    /* Create ffmpeg dxva_context, but only fill it if we have a decoder already. */
    dxva_context *ctx = (dxva_context *)av_mallocz(sizeof(dxva_context));

    if (m_pDecoder)
    {
        FillHWContext(ctx);
    }

    m_pAVCtx->thread_count = 1;
    m_pAVCtx->thread_type = 0;
    m_pAVCtx->hwaccel_context = ctx;
    m_pAVCtx->get_format = get_dxva2_format;
    m_pAVCtx->get_buffer2 = get_dxva2_buffer;
    m_pAVCtx->opaque = this;

    m_pAVCtx->slice_flags |= SLICE_FLAG_ALLOW_FIELD;

    // disable error conealment in hwaccel mode, it doesn't work either way
    m_pAVCtx->error_concealment = 0;
    av_opt_set_int(m_pAVCtx, "enable_er", 0, AV_OPT_SEARCH_CHILDREN);

    return S_OK;
}

HRESULT CDecDXVA2::PostDecode()
{
    if (m_bFailHWDecode)
    {
        DbgLog((LOG_TRACE, 10, L"::PostDecode(): HW Decoder failed, falling back to software decoding"));
        return E_FAIL;
    }
    return S_OK;
}

STDMETHODIMP CDecDXVA2::FlushFromAllocator()
{
    if (m_pAVCtx && avcodec_is_open(m_pAVCtx))
        avcodec_flush_buffers(m_pAVCtx);
    FlushDisplayQueue(FALSE);

    return S_OK;
}

STDMETHODIMP CDecDXVA2::Flush()
{
    CDecAvcodec::Flush();
    FlushDisplayQueue(FALSE);

    // the frames before a discontinuity are no reference for the ones after it
    ReleaseDeintHistory();

#ifdef DEBUG
    int used = 0;
    for (int i = 0; i < m_NumSurfaces; i++)
    {
        d3d_surface_t *s = &m_pSurfaces[i];
        if (s->used)
        {
            used++;
        }
    }
    if (used > 0)
    {
        DbgLog((LOG_TRACE, 10, L"WARNING! %d frames still in use after flush", used));
    }
#endif

    // This solves an issue with corruption after seeks on AMD systems, see JIRA LAV-5
    if (m_dwVendorId == VEND_ID_ATI && m_nCodecId == AV_CODEC_ID_H264 && m_pDecoder)
    {
        if (m_bNative && m_pDXVA2Allocator)
        {
            // The allocator needs to be locked because flushes can happen async to other graph events
            // and in the worst case the allocator is decommited while we're using it.
            CAutoLock allocatorLock(m_pDXVA2Allocator);
            if (m_pDXVA2Allocator->IsCommited())
                CreateDXVA2Decoder(m_NumSurfaces, m_pRawSurface);
        }
        else if (!m_bNative)
            CreateDXVA2Decoder();
    }

    return S_OK;
}

STDMETHODIMP CDecDXVA2::FlushDisplayQueue(BOOL bDeliver)
{
    for (int i = 0; i < m_DisplayDelay; ++i)
    {
        if (m_FrameQueue[m_FrameQueuePosition])
        {
            if (bDeliver)
            {
                DeliverDXVA2Frame(m_FrameQueue[m_FrameQueuePosition]);
                m_FrameQueue[m_FrameQueuePosition] = nullptr;
            }
            else
            {
                ReleaseFrame(&m_FrameQueue[m_FrameQueuePosition]);
            }
        }
        m_FrameQueuePosition = (m_FrameQueuePosition + 1) % m_DisplayDelay;
    }

    return S_OK;
}

STDMETHODIMP CDecDXVA2::EndOfStream()
{
    CDecAvcodec::EndOfStream();

    // Flush display queue
    FlushDisplayQueue(TRUE);

    return S_OK;
}

HRESULT CDecDXVA2::HandleDXVA2Frame(LAVFrame *pFrame)
{
    if (pFrame->flags & LAV_FRAME_FLAG_FLUSH)
    {
        if (!m_bNative)
        {
            FlushDisplayQueue(TRUE);
        }
        Deliver(pFrame);
        return S_OK;
    }
    if (m_bNative)
    {
        DeliverDXVA2Frame(pFrame);
        return S_OK;
    }

    // Hardware deinterlacing turns an interlaced frame into one or two progressive frames.
    // If it is not possible, the frame is passed on unchanged.
    LAVFrame *pSecondField = nullptr;
    if (pFrame->interlaced && IsHWDeintEnabled())
        DeinterlaceFrame(pFrame, &pSecondField);
    else
        ReleaseDeintHistory();

    // the surfaces are converted last, right before they are read back
    if (IsHWConvertEnabled())
        ConvertFrame(pFrame);
    if (pSecondField && IsHWConvertEnabled())
        ConvertFrame(pSecondField);

    QueueDXVA2Frame(pFrame);
    if (pSecondField)
        QueueDXVA2Frame(pSecondField);

    return S_OK;
}

/*
 * Read-ahead of the queued frames in the copy-back path.
 *
 * Locking a surface makes the driver download it from the GPU, and the call does not return before that
 * is done. The frames wait in the display queue before they are delivered, so a worker thread locks the
 * surface of a frame as soon as it is queued. When the frame is delivered, its data is usually there
 * already and only has to be copied.
 *
 * The frame carries the state of its lock in place of its private data, which is put back before the
 * frame is destroyed. The frames can outlive the decoder, which is why they share the locker with it.
 */
struct DXVA2ReadAhead;

class CDXVA2SurfaceLocker
{
  public:
    CDXVA2SurfaceLocker() { m_Thread = std::thread(&CDXVA2SurfaceLocker::Run, this); }

    // stops the worker, surfaces which are not locked yet are left alone
    void Stop();

    void Queue(DXVA2ReadAhead *pJob);
    // waits until the worker is done with the job, or takes it away from the worker
    void Finish(DXVA2ReadAhead *pJob);

  private:
    void Run();

    std::mutex m_Lock;
    std::condition_variable m_Cond;
    std::deque<DXVA2ReadAhead *> m_Jobs;
    DXVA2ReadAhead *m_pActive = nullptr;
    std::thread m_Thread;
    bool m_bStop = false;
};

struct DXVA2ReadAhead
{
    std::shared_ptr<CDXVA2SurfaceLocker> pLocker;
    IDirect3DSurface9 *pSurface = nullptr; // kept alive by the private data of the frame
    bool bLocked = false;
    D3DLOCKED_RECT LockedRect{};

    // what the frame had before
    void *priv_data = nullptr;
    void (*destruct)(struct LAVFrame *) = nullptr;
};

void CDXVA2SurfaceLocker::Run()
{
    std::unique_lock<std::mutex> lock(m_Lock);
    for (;;)
    {
        m_Cond.wait(lock, [this] { return m_bStop || !m_Jobs.empty(); });
        if (m_bStop)
            break;

        DXVA2ReadAhead *pJob = m_Jobs.front();
        m_Jobs.pop_front();
        m_pActive = pJob;

        // the download happens in here
        lock.unlock();
        D3DLOCKED_RECT LockedRect{};
        const HRESULT hr = pJob->pSurface->LockRect(&LockedRect, nullptr, D3DLOCK_READONLY);
        lock.lock();

        pJob->bLocked = SUCCEEDED(hr);
        pJob->LockedRect = LockedRect;
        m_pActive = nullptr;
        m_Cond.notify_all();
    }
}

void CDXVA2SurfaceLocker::Stop()
{
    {
        std::lock_guard<std::mutex> lock(m_Lock);
        m_bStop = true;
        m_Jobs.clear();
    }
    m_Cond.notify_all();
    if (m_Thread.joinable())
        m_Thread.join();
}

void CDXVA2SurfaceLocker::Queue(DXVA2ReadAhead *pJob)
{
    {
        std::lock_guard<std::mutex> lock(m_Lock);
        if (m_bStop)
            return;
        m_Jobs.push_back(pJob);
    }
    m_Cond.notify_all();
}

void CDXVA2SurfaceLocker::Finish(DXVA2ReadAhead *pJob)
{
    std::unique_lock<std::mutex> lock(m_Lock);
    for (auto it = m_Jobs.begin(); it != m_Jobs.end(); ++it)
    {
        if (*it == pJob)
        {
            m_Jobs.erase(it);
            return;
        }
    }
    m_Cond.wait(lock, [this, pJob] { return m_pActive != pJob; });
}

static void dxva2_readahead_frame_free(LAVFrame *pFrame)
{
    DXVA2ReadAhead *pJob = (DXVA2ReadAhead *)pFrame->priv_data;

    pJob->pLocker->Finish(pJob);
    if (pJob->bLocked)
        pJob->pSurface->UnlockRect();

    // release what the frame had before
    pFrame->priv_data = pJob->priv_data;
    pFrame->destruct = pJob->destruct;
    delete pJob;

    if (pFrame->destruct)
        pFrame->destruct(pFrame);
}

static bool dxva2_readahead_lock(LAVFrame *pFrame, LAVDirectBuffer *pBuffer)
{
    ASSERT(pFrame && pBuffer);
    DXVA2ReadAhead *pJob = (DXVA2ReadAhead *)pFrame->priv_data;

    pJob->pLocker->Finish(pJob);
    if (!pJob->bLocked)
    {
        // not read ahead, or unlocked before
        HRESULT hr = pJob->pSurface->LockRect(&pJob->LockedRect, nullptr, D3DLOCK_READONLY);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"pSurface->LockRect failed (hr: %X)", hr));
            return false;
        }
        pJob->bLocked = true;
    }

    D3DSURFACE_DESC surfaceDesc;
    pJob->pSurface->GetDesc(&surfaceDesc);

    memset(pBuffer, 0, sizeof(*pBuffer));

    pBuffer->Width = surfaceDesc.Width;
    pBuffer->Height = surfaceDesc.Height;

    pBuffer->data[0] = (BYTE *)pJob->LockedRect.pBits;
    pBuffer->data[1] = pBuffer->data[0] + surfaceDesc.Height * pJob->LockedRect.Pitch;

    pBuffer->stride[0] = pJob->LockedRect.Pitch;
    pBuffer->stride[1] = pJob->LockedRect.Pitch;
    return true;
}

static void dxva2_readahead_unlock(LAVFrame *pFrame)
{
    ASSERT(pFrame);
    DXVA2ReadAhead *pJob = (DXVA2ReadAhead *)pFrame->priv_data;

    if (pJob->bLocked)
    {
        pJob->pSurface->UnlockRect();
        pJob->bLocked = false;
    }
}

void CDecDXVA2::StartReadAhead(LAVFrame *pFrame)
{
    if (!m_pSurfaceLocker)
        m_pSurfaceLocker = std::make_shared<CDXVA2SurfaceLocker>();

    DXVA2ReadAhead *pJob = new DXVA2ReadAhead();
    pJob->pLocker = m_pSurfaceLocker;
    pJob->pSurface = (IDirect3DSurface9 *)pFrame->data[3];
    pJob->priv_data = pFrame->priv_data;
    pJob->destruct = pFrame->destruct;

    pFrame->priv_data = pJob;
    pFrame->destruct = dxva2_readahead_frame_free;

    m_pSurfaceLocker->Queue(pJob);
}

void CDecDXVA2::StopReadAhead()
{
    if (m_pSurfaceLocker)
    {
        m_pSurfaceLocker->Stop();
        m_pSurfaceLocker.reset();
    }
}

HRESULT CDecDXVA2::QueueDXVA2Frame(LAVFrame *pFrame)
{
    if (m_DisplayDelay == 0)
        return DeliverDXVA2Frame(pFrame);

    // The surface is read while the frame waits in the queue. A surface of the converter or deinterlacer is
    // not used by anything else. A surface of the decoder stays locked while the decoder references it for
    // the following frames, which was only verified with NVIDIA hardware.
    if (m_bDirect && !m_bNative &&
        ((pFrame->flags & LAV_FRAME_FLAG_DIRECT_DETACHED) || m_dwVendorId == VEND_ID_NVIDIA))
        StartReadAhead(pFrame);

    LAVFrame *pQueuedFrame = m_FrameQueue[m_FrameQueuePosition];
    m_FrameQueue[m_FrameQueuePosition] = pFrame;

    m_FrameQueuePosition = (m_FrameQueuePosition + 1) % m_DisplayDelay;

    if (pQueuedFrame)
        DeliverDXVA2Frame(pQueuedFrame);

    return S_OK;
}

HRESULT CDecDXVA2::DeliverDXVA2Frame(LAVFrame *pFrame)
{
    if (m_bNative)
    {
        if (!pFrame->data[0] || !pFrame->data[3])
        {
            DbgLog((LOG_ERROR, 10, L"No sample or surface for DXVA2 frame?!?!"));
            ReleaseFrame(&pFrame);
            return S_FALSE;
        }

        GetPixelFormat(&pFrame->format, &pFrame->bpp, &pFrame->sw_format);
        Deliver(pFrame);
    }
    else
    {
        if (m_bDirect)
        {
            DeliverDirect(pFrame);
        }
        else
        {
            if (CopyFrame(pFrame))
                Deliver(pFrame);
            else
                ReleaseFrame(&pFrame);
        }
    }

    return S_OK;
}

/*
 * Hardware deinterlacing for the copy-back path.
 *
 * Interlaced frames are run through the DXVA2 video processor before they are read back. The processor
 * renders into a surface of the same format as the decoder surfaces, which then takes the place of the
 * decoder surface in the frame. These surfaces are handed out through an AVBufferPool: a surface returns
 * to the pool when the frame using it is freed, and the pool and its surfaces are destroyed once the
 * decoder has released the pool and the last frame is gone.
 *
 * In native mode the frames never leave the GPU, and deinterlacing is up to the renderer.
 */
struct DXVA2DeintPoolCtx
{
    IDirectXVideoProcessorService *pService;
    UINT width;
    UINT height;
    D3DFORMAT format;
    int nMaxSurfaces;
    int nSurfaces; // only accessed from the pool allocator, which runs under the pool lock

    // The decoder frees the libraries when it is destroyed, but the surfaces can be around for longer than
    // that: with zero-copy output they are up to the filters downstream. The pool is the last to go, and it
    // keeps the libraries loaded until then.
    HMODULE hD3D9Lib = LoadLibrary(L"d3d9.dll");
    HMODULE hDXVA2Lib = LoadLibrary(L"dxva2.dll");
};

static void dxva2_deint_surface_free(void *opaque, uint8_t *data)
{
    ((IDirect3DSurface9 *)data)->Release();
}

static AVBufferRef *dxva2_deint_surface_alloc(void *opaque, size_t size)
{
    DXVA2DeintPoolCtx *ctx = (DXVA2DeintPoolCtx *)opaque;

    // bound the memory used; when exhausted, the frame is delivered as it is
    if (ctx->nSurfaces >= ctx->nMaxSurfaces)
        return nullptr;

    IDirect3DSurface9 *pSurface = nullptr;
    HRESULT hr = ctx->pService->CreateSurface(ctx->width, ctx->height, 0, ctx->format, D3DPOOL_DEFAULT, 0,
                                              DXVA2_VideoProcessorRenderTarget, &pSurface, nullptr);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Creation of a deinterlacer surface failed with hr: %X", hr));
        return nullptr;
    }

    AVBufferRef *pBuffer = av_buffer_create((uint8_t *)pSurface, size, dxva2_deint_surface_free, nullptr, 0);
    if (pBuffer == nullptr)
    {
        pSurface->Release();
        return nullptr;
    }

    ctx->nSurfaces++;
    return pBuffer;
}

// A surface which is not part of a pool. It is freed when the frame using it is.
struct DXVA2UnpooledSurface
{
    IDirectXVideoProcessorService *pService;
    HMODULE hD3D9Lib;
    HMODULE hDXVA2Lib;
};

static void dxva2_unpooled_surface_free(void *opaque, uint8_t *data)
{
    DXVA2UnpooledSurface *ctx = (DXVA2UnpooledSurface *)opaque;
    ((IDirect3DSurface9 *)data)->Release();
    SafeRelease(&ctx->pService);

    // nothing of the device is used past this point
    if (ctx->hDXVA2Lib)
        FreeLibrary(ctx->hDXVA2Lib);
    if (ctx->hD3D9Lib)
        FreeLibrary(ctx->hD3D9Lib);
    delete ctx;
}

static AVBufferRef *dxva2_unpooled_surface_alloc(IDirectXVideoProcessorService *pService, UINT width, UINT height,
                                                 D3DFORMAT format)
{
    DXVA2UnpooledSurface *ctx = new DXVA2UnpooledSurface();
    ctx->pService = pService;
    ctx->pService->AddRef();
    ctx->hD3D9Lib = LoadLibrary(L"d3d9.dll");
    ctx->hDXVA2Lib = LoadLibrary(L"dxva2.dll");

    IDirect3DSurface9 *pSurface = nullptr;
    AVBufferRef *pBuffer = nullptr;
    if (SUCCEEDED(pService->CreateSurface(width, height, 0, format, D3DPOOL_DEFAULT, 0,
                                          DXVA2_VideoProcessorRenderTarget, &pSurface, nullptr)))
        pBuffer =
            av_buffer_create((uint8_t *)pSurface, sizeof(IDirect3DSurface9 *), dxva2_unpooled_surface_free, ctx, 0);

    if (pBuffer == nullptr)
    {
        SafeRelease(&pSurface);
        SafeRelease(&ctx->pService);
        if (ctx->hDXVA2Lib)
            FreeLibrary(ctx->hDXVA2Lib);
        if (ctx->hD3D9Lib)
            FreeLibrary(ctx->hD3D9Lib);
        delete ctx;
    }

    return pBuffer;
}

static void dxva2_deint_pool_free(void *opaque)
{
    DXVA2DeintPoolCtx *ctx = (DXVA2DeintPoolCtx *)opaque;
    SafeRelease(&ctx->pService);

    // nothing of the device is used past this point
    if (ctx->hDXVA2Lib)
        FreeLibrary(ctx->hDXVA2Lib);
    if (ctx->hD3D9Lib)
        FreeLibrary(ctx->hD3D9Lib);
    delete ctx;
}

static void dxva2_deint_frame_free(LAVFrame *pFrame)
{
    // returns the surface to its pool
    av_buffer_unref((AVBufferRef **)&pFrame->priv_data);
}

BOOL CDecDXVA2::IsHWDeintEnabled()
{
    return !m_bNative && !m_bDeintFailed && m_pSettings->GetHWAccelDeintMode() != HWDeintMode_Weave;
}

STDMETHODIMP_(BOOL) CDecDXVA2::IsInterlaced(BOOL bAllowGuess)
{
    // all frames are delivered progressive
    if (IsHWDeintEnabled())
        return FALSE;

    return __super::IsInterlaced(bAllowGuess);
}

void CDecDXVA2::ReleaseDeintHistory()
{
    for (int i = 0; i < DXVA2_DEINT_PAST_FRAMES; i++)
        av_frame_free(&m_pDeintPastFrames[i]);
}

void CDecDXVA2::DestroyDeinterlacer()
{
    ReleaseDeintHistory();

    // surfaces still used by frames stay valid, the pool is freed when the last one is returned
    av_buffer_pool_uninit(&m_pDeintSurfacePool);
    SafeRelease(&m_pDeintProcessor[0]);
    SafeRelease(&m_pDeintProcessor[1]);
    SafeRelease(&m_pDeintService);
}

HRESULT CDecDXVA2::CreateDeinterlacer(const D3DSURFACE_DESC &surfaceDesc, BOOL bDoubleRate,
                                      REFERENCE_TIME rtFrameDuration)
{
    HRESULT hr = S_OK;
    GUID *pDeviceGuids = nullptr;
    UINT nDeviceGuids = 0;
    GUID deviceGuid = GUID_NULL;
    DXVA2_VideoProcessorCaps deviceCaps{};

    DestroyDeinterlacer();

    DbgLog((LOG_TRACE, 10, L"CDecDXVA2::CreateDeinterlacer(): %ux%u, format %4.4S, frame per field: %d",
            surfaceDesc.Width, surfaceDesc.Height, (const char *)&surfaceDesc.Format, bDoubleRate));

    if (m_pD3DDevMngr == nullptr || m_hDevice == INVALID_HANDLE_VALUE)
        return E_UNEXPECTED;

    hr = m_pD3DDevMngr->GetVideoService(m_hDevice, IID_IDirectXVideoProcessorService, (void **)&m_pDeintService);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Acquiring the video processor service failed with hr: %X", hr));
        goto fail;
    }

    if (rtFrameDuration <= 0)
        rtFrameDuration = 400000;

    ZeroMemory(&m_DeintVideoDesc, sizeof(m_DeintVideoDesc));
    m_DeintVideoDesc.SampleWidth = surfaceDesc.Width;
    m_DeintVideoDesc.SampleHeight = surfaceDesc.Height;
    m_DeintVideoDesc.SampleFormat.SampleFormat = DXVA2_SampleFieldInterleavedEvenFirst;
    m_DeintVideoDesc.Format = surfaceDesc.Format;
    m_DeintVideoDesc.InputSampleFreq.Numerator = 10000000;
    m_DeintVideoDesc.InputSampleFreq.Denominator = (UINT)rtFrameDuration;
    m_DeintVideoDesc.OutputFrameFreq.Numerator = bDoubleRate ? 20000000 : 10000000;
    m_DeintVideoDesc.OutputFrameFreq.Denominator = (UINT)rtFrameDuration;

    hr = m_pDeintService->GetVideoProcessorDeviceGuids(&m_DeintVideoDesc, &nDeviceGuids, &pDeviceGuids);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Querying the video processor devices failed with hr: %X", hr));
        goto fail;
    }

    // The devices are listed in order of quality. Use the first one which deinterlaces and can render into
    // the format of the decoder surfaces, the frames are not converted.
    for (UINT i = 0; i < nDeviceGuids && deviceGuid == GUID_NULL; i++)
    {
        if (pDeviceGuids[i] == DXVA2_VideoProcProgressiveDevice || pDeviceGuids[i] == DXVA2_VideoProcSoftwareDevice)
            continue;

        D3DFORMAT *pFormats = nullptr;
        UINT nFormats = 0;
        if (FAILED(m_pDeintService->GetVideoProcessorRenderTargets(pDeviceGuids[i], &m_DeintVideoDesc, &nFormats,
                                                                   &pFormats)))
            continue;

        BOOL bFormatSupported = FALSE;
        for (UINT j = 0; j < nFormats; j++)
            bFormatSupported = bFormatSupported || (pFormats[j] == surfaceDesc.Format);
        CoTaskMemFree(pFormats);

        DXVA2_VideoProcessorCaps caps{};
        if (!bFormatSupported || FAILED(m_pDeintService->GetVideoProcessorCaps(pDeviceGuids[i], &m_DeintVideoDesc,
                                                                               surfaceDesc.Format, &caps)))
            continue;

        DbgLog((LOG_TRACE, 10, L"-> Device %s: deinterlace tech %X, past frames: %u, future frames: %u",
                WStringFromGUID(pDeviceGuids[i]).c_str(), caps.DeinterlaceTechnology, caps.NumBackwardRefSamples,
                caps.NumForwardRefSamples));

        // frames are processed as they are decoded, there are no future frames to offer
        if (caps.NumForwardRefSamples > 0)
            continue;

        deviceGuid = pDeviceGuids[i];
        deviceCaps = caps;
    }
    CoTaskMemFree(pDeviceGuids);

    if (deviceGuid == GUID_NULL)
    {
        DbgLog((LOG_ERROR, 10, L"-> No video processor device deinterlaces this format"));
        hr = E_FAIL;
        goto fail;
    }

    DbgLog((LOG_TRACE, 10, L"-> Using device %s", WStringFromGUID(deviceGuid).c_str()));

    // Drivers do not agree on what selects the field which is rendered: the time of the target frame as
    // documented, or (NVIDIA) only the field order the processor was created for. A processor created for
    // the field order which starts with the wanted field, asked for its first field, gives the same
    // result with both, so one processor is created for each field order.
    for (int i = 0; i < 2; i++)
    {
        DXVA2_VideoDesc videoDesc = m_DeintVideoDesc;
        videoDesc.SampleFormat.SampleFormat =
            (i == 0) ? DXVA2_SampleFieldInterleavedEvenFirst : DXVA2_SampleFieldInterleavedOddFirst;

        hr =
            m_pDeintService->CreateVideoProcessor(deviceGuid, &videoDesc, surfaceDesc.Format, 0, &m_pDeintProcessor[i]);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Creating the video processor failed with hr: %X", hr));
            goto fail;
        }
    }

    // The frames are only deinterlaced, the picture controls stay at their neutral values
    {
        static const UINT procAmpProps[] = {DXVA2_ProcAmp_Brightness, DXVA2_ProcAmp_Contrast, DXVA2_ProcAmp_Hue,
                                            DXVA2_ProcAmp_Saturation};
        DXVA2_Fixed32 *procAmpValues[] = {&m_DeintProcAmp.Brightness, &m_DeintProcAmp.Contrast, &m_DeintProcAmp.Hue,
                                          &m_DeintProcAmp.Saturation};

        m_DeintProcAmp.Brightness = m_DeintProcAmp.Hue = DXVA2FloatToFixed(0.0f);
        m_DeintProcAmp.Contrast = m_DeintProcAmp.Saturation = DXVA2FloatToFixed(1.0f);

        for (int i = 0; i < countof(procAmpProps); i++)
        {
            DXVA2_ValueRange range{};
            if ((deviceCaps.ProcAmpControlCaps & procAmpProps[i]) &&
                SUCCEEDED(m_pDeintService->GetProcAmpRange(deviceGuid, &m_DeintVideoDesc, surfaceDesc.Format,
                                                           procAmpProps[i], &range)))
                *procAmpValues[i] = range.DefaultValue;
        }
    }

    // surfaces the processor renders into
    {
        DXVA2DeintPoolCtx *ctx = new DXVA2DeintPoolCtx();
        ctx->pService = m_pDeintService;
        ctx->pService->AddRef();
        ctx->width = surfaceDesc.Width;
        ctx->height = surfaceDesc.Height;
        ctx->format = surfaceDesc.Format;
        ctx->nMaxSurfaces = DXVA2_DEINT_SURFACES_MAX;

        m_pDeintSurfacePool =
            av_buffer_pool_init2(sizeof(IDirect3DSurface9 *), ctx, dxva2_deint_surface_alloc, dxva2_deint_pool_free);
        if (m_pDeintSurfacePool == nullptr)
        {
            dxva2_deint_pool_free(ctx);
            hr = E_OUTOFMEMORY;
            goto fail;
        }
    }

    m_nDeintPastFrames = min(deviceCaps.NumBackwardRefSamples, (UINT)DXVA2_DEINT_PAST_FRAMES);
    m_bDeintDoubleRate = bDoubleRate;
    m_rtDeintFrameDuration = rtFrameDuration;
    m_nDeintFrameCounter = 0;

    return S_OK;

fail:
    DestroyDeinterlacer();
    return hr;
}

// Create the frame of the second field: same properties as the first one, but no buffers
static LAVFrame *dxva2_alloc_field_frame(ILAVVideoCallback *pCallback, const LAVFrame *pFrame)
{
    LAVFrame *pField = nullptr;
    if (FAILED(pCallback->AllocateFrame(&pField)))
        return nullptr;

    *pField = *pFrame;
    memset(pField->data, 0, sizeof(pField->data));
    memset(pField->stereo, 0, sizeof(pField->stereo));
    memset(pField->stride, 0, sizeof(pField->stride));
    pField->destruct = nullptr;
    pField->priv_data = nullptr;
    pField->side_data = nullptr;
    pField->side_data_count = 0;

    for (int i = 0; i < pFrame->side_data_count; i++)
    {
        BYTE *pData = AddLAVFrameSideData(pField, pFrame->side_data[i].guidType, pFrame->side_data[i].size);
        if (pData)
            memcpy(pData, pFrame->side_data[i].data, pFrame->side_data[i].size);
    }

    return pField;
}

// Deinterlace a hardware frame. On success, the frame references a progressive surface of the
// deinterlacer instead of the decoder surface, and with frame-per-field output ppSecondField receives
// the frame of the second field. On failure the frame is left untouched.
HRESULT CDecDXVA2::DeinterlaceFrame(LAVFrame *pFrame, LAVFrame **ppSecondField)
{
    AVFrame *src = (AVFrame *)pFrame->priv_data;
    IDirect3DSurface9 *pSurface = (IDirect3DSurface9 *)pFrame->data[3];
    const BOOL bDoubleRate = m_pSettings->GetHWAccelDeintOutput() == DeintOutput_FramePerField;
    HRESULT hr = S_OK;

    *ppSecondField = nullptr;

    // the media type falls back to the frame rate of the input when the decoder does not know one
    REFERENCE_TIME rtFrameDuration = pFrame->avgFrameDuration;
    if (rtFrameDuration == AV_NOPTS_VALUE || rtFrameDuration <= 0)
    {
        CMediaType &mt = m_pCallback->GetInputMediaType();
        rtFrameDuration = 0;
        videoFormatTypeHandler(mt.Format(), mt.FormatType(), nullptr, &rtFrameDuration, nullptr, nullptr);
    }

    D3DSURFACE_DESC surfaceDesc{};
    pSurface->GetDesc(&surfaceDesc);

    if (m_pDeintProcessor[0] == nullptr || m_DeintVideoDesc.SampleWidth != surfaceDesc.Width ||
        m_DeintVideoDesc.SampleHeight != surfaceDesc.Height || m_DeintVideoDesc.Format != surfaceDesc.Format ||
        m_bDeintDoubleRate != bDoubleRate)
    {
        hr = CreateDeinterlacer(surfaceDesc, bDoubleRate, rtFrameDuration);
        if (FAILED(hr))
        {
            // not supported by this device, deliver the frames interlaced from now on
            m_bDeintFailed = TRUE;
            return hr;
        }
    }

    // The frames are placed on a continuous timeline, the current one last
    const REFERENCE_TIME rtDeintStart = m_nDeintFrameCounter * m_rtDeintFrameDuration;
    const RECT rect = {0, 0, (LONG)surfaceDesc.Width, (LONG)surfaceDesc.Height};

    DXVA2_VideoSample samples[DXVA2_DEINT_PAST_FRAMES + 1]{};
    UINT nSamples = 0;
    for (int i = (int)m_nDeintPastFrames - 1; i >= 0; i--)
    {
        if (m_pDeintPastFrames[i] == nullptr)
            continue;

        samples[nSamples].Start = rtDeintStart - (i + 1) * m_rtDeintFrameDuration;
        samples[nSamples].End = samples[nSamples].Start + m_rtDeintFrameDuration;
        samples[nSamples].SrcSurface = (IDirect3DSurface9 *)m_pDeintPastFrames[i]->data[3];
        nSamples++;
    }
    samples[nSamples].Start = rtDeintStart;
    samples[nSamples].End = rtDeintStart + m_rtDeintFrameDuration;
    samples[nSamples].SrcSurface = pSurface;
    nSamples++;

    for (UINT i = 0; i < nSamples; i++)
    {
        samples[i].SampleFormat = pFrame->ext_format;
        samples[i].SrcRect = rect;
        samples[i].DstRect = rect;
        samples[i].PlanarAlpha = DXVA2_Fixed32OpaqueAlpha();
    }

    DXVA2_VideoProcessBltParams bltParams{};
    bltParams.TargetFrame = rtDeintStart;
    bltParams.TargetRect = rect;
    bltParams.BackgroundColor.Y = 0x1000;
    bltParams.BackgroundColor.Cb = 0x8000;
    bltParams.BackgroundColor.Cr = 0x8000;
    bltParams.BackgroundColor.Alpha = 0xffff;
    bltParams.DestFormat = pFrame->ext_format;
    bltParams.DestFormat.SampleFormat = DXVA2_SampleProgressiveFrame;
    bltParams.ProcAmpValues = m_DeintProcAmp;
    bltParams.Alpha = DXVA2_Fixed32OpaqueAlpha();

    LAVFrame *pSecondField = nullptr;
    if (bDoubleRate)
        pSecondField = dxva2_alloc_field_frame(m_pCallback, pFrame);

    AVBufferRef *pFieldBuffers[2] = {};
    const int nFields = pSecondField ? 2 : 1;
    for (int field = 0; field < nFields; field++)
    {
        pFieldBuffers[field] = av_buffer_pool_get(m_pDeintSurfacePool);
        if (pFieldBuffers[field] == nullptr)
        {
            hr = E_OUTOFMEMORY;
            break;
        }

        // Render the first field of the field order which starts with the wanted field (see CreateDeinterlacer)
        const BOOL bTopField = (field == 0) ? !!pFrame->tff : !pFrame->tff;
        for (UINT i = 0; i < nSamples; i++)
            samples[i].SampleFormat.SampleFormat =
                bTopField ? DXVA2_SampleFieldInterleavedEvenFirst : DXVA2_SampleFieldInterleavedOddFirst;

        hr = m_pDeintProcessor[bTopField ? 0 : 1]->VideoProcessBlt((IDirect3DSurface9 *)pFieldBuffers[field]->data,
                                                                   &bltParams, samples, nSamples, nullptr);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"CDecDXVA2::DeinterlaceFrame(): Processing failed with hr: %X", hr));
            m_bDeintFailed = TRUE;
            av_buffer_unref(&pFieldBuffers[field]);
            break;
        }
    }

    if (FAILED(hr))
    {
        // a second field without a picture is dropped
        ReleaseFrame(&pSecondField);

        // nothing was done to the frame if its own field failed
        if (pFieldBuffers[0] == nullptr)
            return hr;
    }

    // the frames reference the surfaces of the deinterlacer now
    pFrame->data[3] = pFieldBuffers[0]->data;
    pFrame->priv_data = pFieldBuffers[0];
    pFrame->destruct = dxva2_deint_frame_free;
    pFrame->interlaced = 0;

    if (pSecondField)
    {
        pSecondField->data[3] = pFieldBuffers[1]->data;
        pSecondField->priv_data = pFieldBuffers[1];
        pSecondField->destruct = dxva2_deint_frame_free;
        pSecondField->interlaced = 0;
        pSecondField->repeat = 0;

        if (rtFrameDuration > 0)
            pFrame->avgFrameDuration = pSecondField->avgFrameDuration = rtFrameDuration / 2;

        // split the time of the frame between the two fields
        REFERENCE_TIME rtDuration = rtFrameDuration;
        if (pFrame->rtStop != AV_NOPTS_VALUE && pFrame->rtStop > pFrame->rtStart)
            rtDuration = pFrame->rtStop - pFrame->rtStart;

        if (pFrame->rtStart != AV_NOPTS_VALUE && rtDuration > 0)
        {
            pSecondField->rtStart = pFrame->rtStart + rtDuration / 2;
            pSecondField->rtStop = pFrame->rtStart + rtDuration;
            pFrame->rtStop = pSecondField->rtStart;
        }
        else
        {
            pSecondField->rtStart = pSecondField->rtStop = AV_NOPTS_VALUE;
        }
    }

    // the decoded frame is the reference for the next ones
    if (m_nDeintPastFrames > 0)
    {
        av_frame_free(&m_pDeintPastFrames[m_nDeintPastFrames - 1]);
        for (UINT i = m_nDeintPastFrames - 1; i > 0; i--)
            m_pDeintPastFrames[i] = m_pDeintPastFrames[i - 1];
        m_pDeintPastFrames[0] = src;
    }
    else
    {
        av_frame_free(&src);
    }
    m_nDeintFrameCounter++;

    *ppSecondField = pSecondField;
    return S_OK;
}

/*
 * Conversion to 8-bit on the GPU for the copy-back path.
 *
 * Surfaces with more than 8 bits are converted to NV12 by the DXVA2 video processor before they are read
 * back, which halves the data that has to be copied. The NV12 surface takes the place of the decoder or
 * deinterlacer surface in the frame, its pool works like the one of the deinterlacer.
 */
BOOL CDecDXVA2::IsHWConvertEnabled()
{
    return !m_bNative && !m_bConvertFailed && m_pSettings->GetHWAccelGPUConvert8Bit() &&
           (m_eSurfaceFormat == FOURCC_P010 || m_eSurfaceFormat == FOURCC_P016);
}

void CDecDXVA2::DestroyConverter()
{
    // surfaces still used by frames stay valid, the pool is freed when the last one is returned
    av_buffer_pool_uninit(&m_pConvertSurfacePool);
    SafeRelease(&m_pConvertProcessor);
    SafeRelease(&m_pConvertService);
}

HRESULT CDecDXVA2::CreateConverter(const D3DSURFACE_DESC &surfaceDesc, UINT outputWidth, UINT outputHeight,
                                   REFERENCE_TIME rtFrameDuration)
{
    HRESULT hr = S_OK;
    D3DFORMAT *pFormats = nullptr;
    UINT nFormats = 0;
    BOOL bFormatSupported = FALSE;
    DXVA2_VideoProcessorCaps caps{};

    DestroyConverter();

    DbgLog((LOG_TRACE, 10, L"CDecDXVA2::CreateConverter(): %ux%u, format %4.4S", surfaceDesc.Width, surfaceDesc.Height,
            (const char *)&surfaceDesc.Format));

    if (m_pD3DDevMngr == nullptr || m_hDevice == INVALID_HANDLE_VALUE)
        return E_UNEXPECTED;

    hr = m_pD3DDevMngr->GetVideoService(m_hDevice, IID_IDirectXVideoProcessorService, (void **)&m_pConvertService);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Acquiring the video processor service failed with hr: %X", hr));
        goto fail;
    }

    if (rtFrameDuration <= 0)
        rtFrameDuration = 400000;

    ZeroMemory(&m_ConvertVideoDesc, sizeof(m_ConvertVideoDesc));
    m_ConvertVideoDesc.SampleWidth = surfaceDesc.Width;
    m_ConvertVideoDesc.SampleHeight = surfaceDesc.Height;
    m_ConvertVideoDesc.SampleFormat.SampleFormat = DXVA2_SampleProgressiveFrame;
    m_ConvertVideoDesc.Format = surfaceDesc.Format;
    m_ConvertVideoDesc.InputSampleFreq.Numerator = 10000000;
    m_ConvertVideoDesc.InputSampleFreq.Denominator = (UINT)rtFrameDuration;
    m_ConvertVideoDesc.OutputFrameFreq = m_ConvertVideoDesc.InputSampleFreq;

    // the progressive device does not change the picture other than converting its format
    hr = m_pConvertService->GetVideoProcessorRenderTargets(DXVA2_VideoProcProgressiveDevice, &m_ConvertVideoDesc,
                                                           &nFormats, &pFormats);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Querying the render targets failed with hr: %X", hr));
        goto fail;
    }

    for (UINT i = 0; i < nFormats; i++)
        bFormatSupported = bFormatSupported || (pFormats[i] == (D3DFORMAT)FOURCC_NV12);
    CoTaskMemFree(pFormats);

    if (!bFormatSupported)
    {
        DbgLog((LOG_ERROR, 10, L"-> The video processor does not convert this format to NV12"));
        hr = E_FAIL;
        goto fail;
    }

    hr = m_pConvertService->CreateVideoProcessor(DXVA2_VideoProcProgressiveDevice, &m_ConvertVideoDesc,
                                                 (D3DFORMAT)FOURCC_NV12, 0, &m_pConvertProcessor);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Creating the video processor failed with hr: %X", hr));
        goto fail;
    }

    // The picture controls stay at their neutral values
    m_ConvertProcAmp.Brightness = m_ConvertProcAmp.Hue = DXVA2FloatToFixed(0.0f);
    m_ConvertProcAmp.Contrast = m_ConvertProcAmp.Saturation = DXVA2FloatToFixed(1.0f);
    if (SUCCEEDED(m_pConvertService->GetVideoProcessorCaps(DXVA2_VideoProcProgressiveDevice, &m_ConvertVideoDesc,
                                                           (D3DFORMAT)FOURCC_NV12, &caps)))
    {
        static const UINT procAmpProps[] = {DXVA2_ProcAmp_Brightness, DXVA2_ProcAmp_Contrast, DXVA2_ProcAmp_Hue,
                                            DXVA2_ProcAmp_Saturation};
        DXVA2_Fixed32 *procAmpValues[] = {&m_ConvertProcAmp.Brightness, &m_ConvertProcAmp.Contrast,
                                          &m_ConvertProcAmp.Hue, &m_ConvertProcAmp.Saturation};

        for (int i = 0; i < countof(procAmpProps); i++)
        {
            DXVA2_ValueRange range{};
            if ((caps.ProcAmpControlCaps & procAmpProps[i]) &&
                SUCCEEDED(m_pConvertService->GetProcAmpRange(DXVA2_VideoProcProgressiveDevice, &m_ConvertVideoDesc,
                                                             (D3DFORMAT)FOURCC_NV12, procAmpProps[i], &range)))
                *procAmpValues[i] = range.DefaultValue;
        }
    }

    // surfaces the processor renders into
    {
        DXVA2DeintPoolCtx *ctx = new DXVA2DeintPoolCtx();
        ctx->pService = m_pConvertService;
        ctx->pService->AddRef();
        ctx->width = outputWidth;
        ctx->height = outputHeight;
        ctx->format = (D3DFORMAT)FOURCC_NV12;
        // with zero-copy output the surfaces stay with the filters downstream for as long as they keep the samples
        ctx->nMaxSurfaces =
            DXVA2_DEINT_SURFACES_MAX + (m_pSettings->GetHWAccelZeroCopyOutput() ? DXVA2_ZEROCOPY_SURFACES : 0);

        m_pConvertSurfacePool =
            av_buffer_pool_init2(sizeof(IDirect3DSurface9 *), ctx, dxva2_deint_surface_alloc, dxva2_deint_pool_free);
        if (m_pConvertSurfacePool == nullptr)
        {
            dxva2_deint_pool_free(ctx);
            hr = E_OUTOFMEMORY;
            goto fail;
        }
    }

    m_ConvertOutputWidth = outputWidth;
    m_ConvertOutputHeight = outputHeight;

    return S_OK;

fail:
    DestroyConverter();
    return hr;
}

// Convert a hardware frame to NV12. On success, the frame references a surface of the converter instead
// of the surface it had. On failure the frame is left untouched, and no further frames are converted.
HRESULT CDecDXVA2::ConvertFrame(LAVFrame *pFrame)
{
    IDirect3DSurface9 *pSurface = (IDirect3DSurface9 *)pFrame->data[3];
    HRESULT hr = S_OK;

    D3DSURFACE_DESC surfaceDesc{};
    pSurface->GetDesc(&surfaceDesc);

    // the converted frame is cropped to the picture, which makes it a plain image of the output format
    UINT outputWidth = surfaceDesc.Width, outputHeight = surfaceDesc.Height;
    if (pFrame->width > 0 && pFrame->height > 0)
    {
        outputWidth = min(outputWidth, (UINT)FFALIGN(pFrame->width, 2));
        outputHeight = min(outputHeight, (UINT)FFALIGN(pFrame->height, 2));
    }

    if (m_pConvertProcessor == nullptr || m_ConvertVideoDesc.SampleWidth != surfaceDesc.Width ||
        m_ConvertVideoDesc.SampleHeight != surfaceDesc.Height || m_ConvertVideoDesc.Format != surfaceDesc.Format ||
        m_ConvertOutputWidth != outputWidth || m_ConvertOutputHeight != outputHeight)
    {
        hr = CreateConverter(surfaceDesc, outputWidth, outputHeight, pFrame->avgFrameDuration);
        if (FAILED(hr))
        {
            m_bConvertFailed = TRUE;
            return hr;
        }
    }

    AVBufferRef *pBuffer = av_buffer_pool_get(m_pConvertSurfacePool);

    // The pool is exhausted when filters downstream hold on to many frames (zero-copy output). The frame gets a
    // surface of its own then, the number of which is bound by the samples the allocator downstream hands out.
    if (pBuffer == nullptr)
        pBuffer = dxva2_unpooled_surface_alloc(m_pConvertService, outputWidth, outputHeight, (D3DFORMAT)FOURCC_NV12);

    if (pBuffer == nullptr)
    {
        m_bConvertFailed = TRUE;
        return E_OUTOFMEMORY;
    }

    const RECT rect = {0, 0, (LONG)outputWidth, (LONG)outputHeight};
    const REFERENCE_TIME rtDuration =
        10000000LL * m_ConvertVideoDesc.InputSampleFreq.Denominator / m_ConvertVideoDesc.InputSampleFreq.Numerator;

    // the samples are not converted to another color space, both sides are described the same
    DXVA2_VideoSample sample{};
    sample.Start = 0;
    sample.End = rtDuration;
    sample.SampleFormat = pFrame->ext_format;
    sample.SampleFormat.SampleFormat = DXVA2_SampleProgressiveFrame;
    sample.SrcSurface = pSurface;
    sample.SrcRect = rect;
    sample.DstRect = rect;
    sample.PlanarAlpha = DXVA2_Fixed32OpaqueAlpha();

    DXVA2_VideoProcessBltParams bltParams{};
    bltParams.TargetFrame = 0;
    bltParams.TargetRect = rect;
    bltParams.BackgroundColor.Y = 0x1000;
    bltParams.BackgroundColor.Cb = 0x8000;
    bltParams.BackgroundColor.Cr = 0x8000;
    bltParams.BackgroundColor.Alpha = 0xffff;
    bltParams.DestFormat = sample.SampleFormat;
    bltParams.ProcAmpValues = m_ConvertProcAmp;
    bltParams.Alpha = DXVA2_Fixed32OpaqueAlpha();

    hr = m_pConvertProcessor->VideoProcessBlt((IDirect3DSurface9 *)pBuffer->data, &bltParams, &sample, 1, nullptr);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"CDecDXVA2::ConvertFrame(): Processing failed with hr: %X", hr));
        m_bConvertFailed = TRUE;
        av_buffer_unref(&pBuffer);
        return hr;
    }

    // release the surface the frame had, it references the one of the converter now
    if (pFrame->destruct)
        pFrame->destruct(pFrame);

    pFrame->data[3] = pBuffer->data;
    pFrame->priv_data = pBuffer;
    pFrame->destruct = dxva2_deint_frame_free;

    // The decoder does not reference this surface, it can stay locked for as long as the frame is around.
    // The surface keeps the device alive on its own.
    pFrame->flags |= LAV_FRAME_FLAG_DIRECT_DETACHED;

    return S_OK;
}

// The format of a frame is the one of the surface it references, which may have been converted
void CDecDXVA2::SetFramePixelFormat(LAVFrame *pFrame)
{
    D3DSURFACE_DESC surfaceDesc{};
    ((IDirect3DSurface9 *)pFrame->data[3])->GetDesc(&surfaceDesc);

    if (surfaceDesc.Format == (D3DFORMAT)FOURCC_NV12)
    {
        pFrame->format = pFrame->sw_format = LAVPixFmt_NV12;
        pFrame->bpp = 8;
    }
    else
    {
        pFrame->format = pFrame->sw_format = LAVPixFmt_P016;
        pFrame->bpp = (m_eSurfaceFormat == FOURCC_P016) ? 16 : 10;
    }
}

STDMETHODIMP CDecDXVA2::GetPixelFormat(LAVPixelFormat *pPix, int *pBpp, LAVPixelFormat *pPixSoftware)
{
    // Output is always NV12 or P010, which the GPU may convert to NV12 before it is read back
    if (IsHWConvertEnabled())
    {
        if (pPix)
            *pPix = LAVPixFmt_NV12;
        if (pBpp)
            *pBpp = 8;
        if (pPixSoftware)
            *pPixSoftware = LAVPixFmt_NV12;
        return S_OK;
    }

    if (pPix)
    {
        if (m_bNative)
            *pPix = LAVPixFmt_DXVA2;
        else
            *pPix =
                (m_eSurfaceFormat == FOURCC_P010 || m_eSurfaceFormat == FOURCC_P016) ? LAVPixFmt_P016 : LAVPixFmt_NV12;
    }
    if (pBpp)
        *pBpp = (m_eSurfaceFormat == FOURCC_P016) ? 16 : ((m_eSurfaceFormat == FOURCC_P010) ? 10 : 8);
    if (pPixSoftware)
        *pPixSoftware =
            (m_eSurfaceFormat == FOURCC_P010 || m_eSurfaceFormat == FOURCC_P016) ? LAVPixFmt_P016 : LAVPixFmt_NV12;
    return S_OK;
}

__forceinline bool CDecDXVA2::CopyFrame(LAVFrame *pFrame)
{
    HRESULT hr;
    LPDIRECT3DSURFACE9 pSurface = (LPDIRECT3DSURFACE9)pFrame->data[3];
    SetFramePixelFormat(pFrame);

    D3DSURFACE_DESC surfaceDesc;
    pSurface->GetDesc(&surfaceDesc);

    // A frame which was read ahead has its surface locked already, or is about to. It is unlocked when the
    // frame is freed.
    const bool bReadAhead = (pFrame->destruct == dxva2_readahead_frame_free);

    D3DLOCKED_RECT LockedRect;
    if (bReadAhead)
    {
        LAVDirectBuffer buffer;
        if (!dxva2_readahead_lock(pFrame, &buffer))
            return false;
        LockedRect.pBits = buffer.data[0];
        LockedRect.Pitch = (INT)buffer.stride[0];
    }
    else
    {
        hr = pSurface->LockRect(&LockedRect, nullptr, D3DLOCK_READONLY);
        if (FAILED(hr))
        {
            DbgLog((LOG_TRACE, 10, L"pSurface->LockRect failed (hr: %X)", hr));
            return false;
        }
    }

    // Store AVFrame-based buffers, and reset pFrame
    LAVFrame tmpFrame = *pFrame;
    pFrame->destruct = nullptr;
    pFrame->priv_data = nullptr;

    // side-data shall not be copied to tmpFrame
    tmpFrame.side_data = nullptr;
    tmpFrame.side_data_count = 0;

    // Allocate memory buffers
    hr = AllocLAVFrameBuffers(pFrame, (pFrame->format == LAVPixFmt_P016) ? (LockedRect.Pitch >> 1) : LockedRect.Pitch);
    if (FAILED(hr))
    {
        if (!bReadAhead)
            pSurface->UnlockRect();
        *pFrame = tmpFrame;
        return false;
    }

    // Copy surface onto memory buffers

    const uint8_t *src[4] = {(const uint8_t *)LockedRect.pBits, ((const uint8_t *)LockedRect.pBits) + (LockedRect.Pitch * surfaceDesc.Height), 0, 0};
    const ptrdiff_t src_pitch[4] = {LockedRect.Pitch, LockedRect.Pitch, 0, 0};
    av_image_copy_uc_from(pFrame->data, pFrame->stride, src, src_pitch, (pFrame->format == LAVPixFmt_P016) ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12, pFrame->width, pFrame->height);

    if (!bReadAhead)
        pSurface->UnlockRect();

    // Free AVFrame based buffers, now that we're done
    FreeLAVFrameBuffers(&tmpFrame);

    return true;
}

static bool direct_lock(LAVFrame *pFrame, LAVDirectBuffer *pBuffer)
{
    ASSERT(pFrame && pBuffer);

    HRESULT hr;
    LPDIRECT3DSURFACE9 pSurface = (LPDIRECT3DSURFACE9)pFrame->data[3];

    D3DSURFACE_DESC surfaceDesc;
    pSurface->GetDesc(&surfaceDesc);

    D3DLOCKED_RECT LockedRect;
    hr = pSurface->LockRect(&LockedRect, nullptr, D3DLOCK_READONLY);
    if (FAILED(hr))
    {
        DbgLog((LOG_TRACE, 10, L"pSurface->LockRect failed (hr: %X)", hr));
        return false;
    }

    memset(pBuffer, 0, sizeof(*pBuffer));

    pBuffer->Width = surfaceDesc.Width;
    pBuffer->Height = surfaceDesc.Height;

    pBuffer->data[0] = (BYTE *)LockedRect.pBits;
    pBuffer->data[1] = pBuffer->data[0] + surfaceDesc.Height * LockedRect.Pitch;

    pBuffer->stride[0] = LockedRect.Pitch;
    pBuffer->stride[1] = LockedRect.Pitch;
    return true;
}

static void direct_unlock(LAVFrame *pFrame)
{
    ASSERT(pFrame);
    LPDIRECT3DSURFACE9 pSurface = (LPDIRECT3DSURFACE9)pFrame->data[3];
    pSurface->UnlockRect();
}

bool CDecDXVA2::DeliverDirect(LAVFrame *pFrame)
{
    SetFramePixelFormat(pFrame);
    pFrame->direct = true;
    if (pFrame->destruct == dxva2_readahead_frame_free)
    {
        pFrame->direct_lock = dxva2_readahead_lock;
        pFrame->direct_unlock = dxva2_readahead_unlock;
    }
    else
    {
        pFrame->direct_lock = direct_lock;
        pFrame->direct_unlock = direct_unlock;
    }

    Deliver(pFrame);

    return true;
}

STDMETHODIMP_(DWORD) CDecDXVA2::GetHWAccelNumDevices()
{
    if (m_bNative)
        return 0;

    if (!m_pD3D)
        return 0;

    return m_pD3D->GetAdapterCount();
}

STDMETHODIMP CDecDXVA2::GetHWAccelDeviceInfo(DWORD dwIndex, BSTR *pstrDeviceName, DWORD *dwDeviceIdentifier)
{
    if (m_bNative)
        return E_UNEXPECTED;

    if (!m_pD3D)
        return E_NOINTERFACE;

    D3DADAPTER_IDENTIFIER9 d3dai = {0};
    HRESULT err = m_pD3D->GetAdapterIdentifier(dwIndex, 0, &d3dai);
    if (err != D3D_OK)
        return E_INVALIDARG;

    if (pstrDeviceName)
    {
        int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, d3dai.Description, -1, nullptr, 0);
        if (len == 0)
            return E_FAIL;

        *pstrDeviceName = SysAllocStringLen(nullptr, len);
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, d3dai.Description, -1, *pstrDeviceName, len);
    }

    if (dwDeviceIdentifier)
        *dwDeviceIdentifier = d3dai.DeviceId;

    return S_OK;
}

STDMETHODIMP CDecDXVA2::GetHWAccelActiveDevice(BSTR *pstrDeviceName)
{
    CheckPointer(pstrDeviceName, E_POINTER);

    if (strlen(m_cDeviceName) == 0)
        return E_UNEXPECTED;

    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, m_cDeviceName, -1, nullptr, 0);
    if (len == 0)
        return E_FAIL;

    *pstrDeviceName = SysAllocStringLen(nullptr, len);
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, m_cDeviceName, -1, *pstrDeviceName, len);
    return S_OK;
}
