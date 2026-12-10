/*
 *      Copyright (C) 2017-2021 Hendrik Leppkes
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
 */

#include "stdafx.h"
#include "d3d11va.h"
#include "ID3DVideoMemoryConfiguration.h"
#include "dxva2/dxva_common.h"
#include "moreuuids.h"

#include <d3d11_1.h>

#include "d3d11/ConvertShaderData.h"

#define FF_DXVA2_WORKAROUND_NVIDIA_HEVC_420P12 4

ILAVDecoder *CreateDecoderD3D11()
{
    return new CDecD3D11();
}

HRESULT VerifyD3D11Device(DWORD &dwIndex, DWORD dwDeviceId)
{
    HRESULT hr = S_OK;
    DXGI_ADAPTER_DESC desc;

    HMODULE dxgi = LoadLibrary(L"dxgi.dll");
    if (dxgi == nullptr)
    {
        hr = E_FAIL;
        goto done;
    }

    PFN_CREATE_DXGI_FACTORY1 mCreateDXGIFactory1 = (PFN_CREATE_DXGI_FACTORY1)GetProcAddress(dxgi, "CreateDXGIFactory1");
    if (mCreateDXGIFactory1 == nullptr)
    {
        hr = E_FAIL;
        goto done;
    }

    IDXGIAdapter *pDXGIAdapter = nullptr;
    IDXGIFactory1 *pDXGIFactory = nullptr;

    hr = mCreateDXGIFactory1(IID_IDXGIFactory1, (void **)&pDXGIFactory);
    if (FAILED(hr))
        goto done;

    // check the adapter specified by dwIndex
    hr = pDXGIFactory->EnumAdapters(dwIndex, &pDXGIAdapter);
    if (FAILED(hr))
        goto done;

    // if it matches the device id, then all is well and we're done
    pDXGIAdapter->GetDesc(&desc);
    if (desc.DeviceId == dwDeviceId)
        goto done;

    SafeRelease(&pDXGIAdapter);

    // try to find a device that matches this device id
    UINT i = 0;
    while (SUCCEEDED(pDXGIFactory->EnumAdapters(i, &pDXGIAdapter)))
    {
        pDXGIAdapter->GetDesc(&desc);
        SafeRelease(&pDXGIAdapter);

        if (desc.DeviceId == dwDeviceId)
        {
            dwIndex = i;
            goto done;
        }
        i++;
    }

    // if none is found, fail
    hr = E_FAIL;

done:
    SafeRelease(&pDXGIAdapter);
    SafeRelease(&pDXGIFactory);
    FreeLibrary(dxgi);
    return hr;
}

////////////////////////////////////////////////////////////////////////////////
// D3D11 decoder implementation
////////////////////////////////////////////////////////////////////////////////

static const D3D_FEATURE_LEVEL s_D3D11Levels[] = {
    D3D_FEATURE_LEVEL_12_1,
    D3D_FEATURE_LEVEL_12_0,
    D3D_FEATURE_LEVEL_11_1,
    D3D_FEATURE_LEVEL_11_0,
    D3D_FEATURE_LEVEL_10_1,
    D3D_FEATURE_LEVEL_10_0,
};

static int s_GetD3D11FeatureLevels(int max_fl, const D3D_FEATURE_LEVEL **out)
{
    static const int levels_len = countof(s_D3D11Levels);

    int start = 0;
    for (; start < levels_len; start++)
    {
        if (s_D3D11Levels[start] <= max_fl)
            break;
    }
    *out = &s_D3D11Levels[start];
    return levels_len - start;
}

static DXGI_FORMAT d3d11va_map_sw_to_hw_format(enum AVPixelFormat pix_fmt)
{
    switch (pix_fmt)
    {
    case AV_PIX_FMT_YUV444P: return DXGI_FORMAT_AYUV;
    case AV_PIX_FMT_YUV444P10: return DXGI_FORMAT_Y410;
    case AV_PIX_FMT_YUV444P12:
    case AV_PIX_FMT_YUV444P14:
    case AV_PIX_FMT_YUV444P16: return DXGI_FORMAT_Y416;

    case AV_PIX_FMT_YUV422P: return DXGI_FORMAT_YUY2;
    case AV_PIX_FMT_YUV422P10: return DXGI_FORMAT_Y210;
    case AV_PIX_FMT_YUV422P12:
    case AV_PIX_FMT_YUV422P14:
    case AV_PIX_FMT_YUV422P16: return DXGI_FORMAT_Y216;

    case AV_PIX_FMT_YUV420P12:
    case AV_PIX_FMT_YUV420P14:
    case AV_PIX_FMT_YUV420P16:
    case AV_PIX_FMT_P012:
    case AV_PIX_FMT_P016: return DXGI_FORMAT_P016;
    case AV_PIX_FMT_YUV420P10:
    case AV_PIX_FMT_P010: return DXGI_FORMAT_P010;
    case AV_PIX_FMT_NV12:
    default: return DXGI_FORMAT_NV12;
    }
}

static LAVPixelFormat d3d11va_map_hw_to_lav_format(DXGI_FORMAT dxgiFormat)
{
    switch (dxgiFormat)
    {
    case DXGI_FORMAT_AYUV: return LAVPixFmt_AYUV;
    case DXGI_FORMAT_Y410: return LAVPixFmt_Y410;
    case DXGI_FORMAT_Y416: return LAVPixFmt_Y416;

    case DXGI_FORMAT_YUY2: return LAVPixFmt_YUY2;
    case DXGI_FORMAT_Y210: return LAVPixFmt_Y216;
    case DXGI_FORMAT_Y216: return LAVPixFmt_Y216;

    case DXGI_FORMAT_P010: return LAVPixFmt_P016;
    case DXGI_FORMAT_P016: return LAVPixFmt_P016;
    case DXGI_FORMAT_NV12: return LAVPixFmt_NV12;
    default: ASSERT(0); return LAVPixFmt_NV12;
    }
}

CDecD3D11::CDecD3D11(void)
    : CDecAvcodec()
{
    ZeroMemory(&m_FrameQueue, sizeof(m_FrameQueue));
}

CDecD3D11::~CDecD3D11(void)
{
    DestroyDecoder(true);

    if (m_pAllocator)
        m_pAllocator->DecoderDestruct();
    SafeRelease(&m_pAllocator);
}

STDMETHODIMP CDecD3D11::DestroyDecoder(bool bFull)
{
    for (int i = 0; i < D3D11_QUEUE_SURFACES; i++)
    {
        ReleaseFrame(&m_FrameQueue[i]);
    }

    if (m_pOutputViews)
    {
        for (int i = 0; i < m_nOutputViews; i++)
        {
            SafeRelease(&m_pOutputViews[i]);
        }
        av_freep(&m_pOutputViews);
        m_nOutputViews = 0;
    }

    SafeRelease(&m_pDecoder);
    DestroyDeinterlacer();
    DestroyShaderConverter();
    ReleaseStagingPool();
    av_buffer_unref(&m_pFramesCtx);

    CDecAvcodec::DestroyDecoder();

    if (bFull)
    {
        av_buffer_unref(&m_pDevCtx);

        if (dx.d3d11lib)
        {
            FreeLibrary(dx.d3d11lib);
            dx.d3d11lib = nullptr;
        }

        if (dx.dxgilib)
        {
            FreeLibrary(dx.dxgilib);
            dx.dxgilib = nullptr;
        }
    }

    return S_OK;
}

// ILAVDecoder
STDMETHODIMP CDecD3D11::Init()
{
    // D3D11 decoding requires Windows 8 or newer
    if (!IsWindows8OrNewer())
        return E_NOINTERFACE;

    dx.d3d11lib = LoadLibrary(L"d3d11.dll");
    if (dx.d3d11lib == nullptr)
    {
        DbgLog((LOG_TRACE, 10, L"Cannot open d3d11.dll"));
        return E_FAIL;
    }

    dx.mD3D11CreateDevice = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(dx.d3d11lib, "D3D11CreateDevice");
    if (dx.mD3D11CreateDevice == nullptr)
    {
        DbgLog((LOG_TRACE, 10, L"D3D11CreateDevice not available"));
        return E_FAIL;
    }

    dx.dxgilib = LoadLibrary(L"dxgi.dll");
    if (dx.dxgilib == nullptr)
    {
        DbgLog((LOG_TRACE, 10, L"Cannot open dxgi.dll"));
        return E_FAIL;
    }

    dx.mCreateDXGIFactory1 = (PFN_CREATE_DXGI_FACTORY1)GetProcAddress(dx.dxgilib, "CreateDXGIFactory1");
    if (dx.mCreateDXGIFactory1 == nullptr)
    {
        DbgLog((LOG_TRACE, 10, L"CreateDXGIFactory1 not available"));
        return E_FAIL;
    }

    return S_OK;
}

STDMETHODIMP CDecD3D11::Check()
{
    // attempt creating a hardware device with video support
    // by passing nullptr to the device parameter, no actual device will be created and only support will be checked

    // do probing agains level 11.1 only, to avoid complex checking logic here
    const D3D_FEATURE_LEVEL *levels = NULL;
    int level_count = s_GetD3D11FeatureLevels(D3D_FEATURE_LEVEL_11_1, &levels);

    HRESULT hr =
        dx.mD3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                       levels, level_count, D3D11_SDK_VERSION, nullptr, nullptr, nullptr);
    return hr;
}

STDMETHODIMP CDecD3D11::InitAllocator(IMemAllocator **ppAlloc)
{
    HRESULT hr = S_OK;
    if (m_bReadBackFallback)
        return E_NOTIMPL;

    if (m_pAllocator == nullptr)
    {
        m_pAllocator = new CD3D11SurfaceAllocator(this, &hr);
        if (!m_pAllocator)
        {
            return E_OUTOFMEMORY;
        }
        if (FAILED(hr))
        {
            SAFE_DELETE(m_pAllocator);
            return hr;
        }

        // Hold a reference on the allocator
        m_pAllocator->AddRef();
    }

    // return the proper interface
    return m_pAllocator->QueryInterface(__uuidof(IMemAllocator), (void **)ppAlloc);
}

STDMETHODIMP CDecD3D11::CreateD3D11Device(UINT nDeviceIndex, ID3D11Device **ppDevice, DXGI_ADAPTER_DESC *pDesc)
{
    ID3D11Device *pD3D11Device = nullptr;

    // create DXGI factory
    IDXGIAdapter *pDXGIAdapter = nullptr;
    IDXGIFactory1 *pDXGIFactory = nullptr;
    HRESULT hr = dx.mCreateDXGIFactory1(IID_IDXGIFactory1, (void **)&pDXGIFactory);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> DXGIFactory creation failed"));
        goto fail;
    }

    // find the adapter
enum_adapter:
    hr = pDXGIFactory->EnumAdapters(nDeviceIndex, &pDXGIAdapter);
    if (FAILED(hr))
    {
        if (nDeviceIndex != 0)
        {
            DbgLog(
                (LOG_ERROR, 10, L"-> Requested DXGI device %d not available, falling back to default", nDeviceIndex));
            nDeviceIndex = 0;
            hr = pDXGIFactory->EnumAdapters(0, &pDXGIAdapter);
        }

        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Failed to enumerate a valid DXGI device"));
            goto fail;
        }
    }

    // Create a device with video support, and BGRA support for Direct2D interoperability (drawing UI, etc)
    UINT nCreationFlags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL max_level = D3D_FEATURE_LEVEL_12_1;
    D3D_FEATURE_LEVEL d3dFeatureLevel;

    do
    {
        const D3D_FEATURE_LEVEL *levels = NULL;
        int level_count = s_GetD3D11FeatureLevels(max_level, &levels);
        hr = dx.mD3D11CreateDevice(pDXGIAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, nCreationFlags, levels, level_count,
                                   D3D11_SDK_VERSION, &pD3D11Device, &d3dFeatureLevel, nullptr);

        if (SUCCEEDED(hr))
            break;

        // 12.0+ devices fail on Windows 8.1, try without it
        if (max_level >= D3D_FEATURE_LEVEL_12_0)
        {
            max_level = D3D_FEATURE_LEVEL_11_1;
            continue;
        }

        break;
    } while (true);

    if (FAILED(hr))
    {
        if (nDeviceIndex != 0)
        {
            DbgLog((
                LOG_ERROR, 10,
                L"-> Failed to create a D3D11 device with video support on requested device %d, re-trying with default",
                nDeviceIndex));
            SafeRelease(&pDXGIAdapter);
            nDeviceIndex = 0;
            goto enum_adapter;
        }

        DbgLog((LOG_ERROR, 10, L"-> Failed to create a D3D11 device with video support"));
        goto fail;
    }

    DbgLog((LOG_TRACE, 10, L"-> Created D3D11 device with feature level %d.%d", d3dFeatureLevel >> 12,
            (d3dFeatureLevel >> 8) & 0xF));

    // enable multithreaded protection
    ID3D10Multithread *pMultithread = nullptr;
    hr = pD3D11Device->QueryInterface(&pMultithread);
    if (SUCCEEDED(hr))
    {
        pMultithread->SetMultithreadProtected(TRUE);
        SafeRelease(&pMultithread);
    }

    // store adapter info
    if (pDesc)
    {
        ZeroMemory(pDesc, sizeof(*pDesc));
        pDXGIAdapter->GetDesc(pDesc);
    }

    // return device
    *ppDevice = pD3D11Device;

fail:
    SafeRelease(&pDXGIFactory);
    SafeRelease(&pDXGIAdapter);
    return hr;
}

STDMETHODIMP CDecD3D11::PostConnect(IPin *pPin)
{
    DbgLog((LOG_TRACE, 10, L"CDecD3D11::PostConnect()"));
    HRESULT hr = S_OK;

    ID3D11DecoderConfiguration *pD3D11DecoderConfiguration = nullptr;
    hr = pPin->QueryInterface(&pD3D11DecoderConfiguration);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> ID3D11DecoderConfiguration not available, using fallback mode"));
    }

    // Release old D3D resources, we're about to re-init
    m_pCallback->ReleaseAllDXVAResources();

    // free the decoder to force a re-init down the line
    SafeRelease(&m_pDecoder);

    // nothing made with the old device may be used with the new one
    FlushDisplayQueue(FALSE);
    DestroyDeinterlacer();
    DestroyShaderConverter();
    ReleaseStagingPool();

    // and the old device
    av_buffer_unref(&m_pDevCtx);

    // device id
    UINT nDevice = m_pSettings->GetHWAccelDeviceIndex(HWAccel_D3D11, nullptr);

    // in automatic mode use the device the renderer gives us
    if (nDevice == LAVHWACCEL_DEVICE_DEFAULT && pD3D11DecoderConfiguration)
    {
        nDevice = pD3D11DecoderConfiguration->GetD3D11AdapterIndex();
    }
    else
    {
        // if a device is specified manually, fallback to copy-back and use the selected device
        SafeRelease(&pD3D11DecoderConfiguration);

        // use the configured device
        if (nDevice == LAVHWACCEL_DEVICE_DEFAULT)
            nDevice = 0;
    }

    // create the device
    ID3D11Device *pD3D11Device = nullptr;
    hr = CreateD3D11Device(nDevice, &pD3D11Device, &m_AdapterDesc);
    if (FAILED(hr))
    {
        goto fail;
    }

    // allocate and fill device context
    m_pDevCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;
    pDeviceContext->device = pD3D11Device;

    // check for texture flags
    ID3D11DecoderTextureConfiguration *pD3D11TextureConfig = nullptr;
    if (pD3D11DecoderConfiguration)
    {
        hr = pPin->QueryInterface(&pD3D11TextureConfig);
        if (FAILED(hr))
            DbgLog((LOG_ERROR, 10, L"-> ID3D11DecoderTextureConfiguration not available, using default flags"));
    }

    if (pD3D11TextureConfig) // renderer provided flags
    {
        pDeviceContext->BindFlags = D3D11_BIND_DECODER | pD3D11TextureConfig->GetD3D11TextureBindFlags();
        pDeviceContext->MiscFlags = pD3D11TextureConfig->GetD3D11TextureMiscFlags();

        SafeRelease(&pD3D11TextureConfig);
    }
    else if (pD3D11DecoderConfiguration) // default flags for a D3D11-capable renderer
    {
        pDeviceContext->BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;
        pDeviceContext->MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    }
    else // flags for copy-back
    {
        pDeviceContext->BindFlags = D3D11_BIND_DECODER;
        pDeviceContext->MiscFlags = 0;
    }

    // finalize the context
    int ret = av_hwdevice_ctx_init(m_pDevCtx);
    if (ret < 0)
    {
        av_buffer_unref(&m_pDevCtx);
        goto fail;
    }

    // enable multithreaded protection
    ID3D10Multithread *pMultithread = nullptr;
    hr = pDeviceContext->device_context->QueryInterface(&pMultithread);
    if (SUCCEEDED(hr))
    {
        pMultithread->SetMultithreadProtected(TRUE);
        SafeRelease(&pMultithread);
    }

    // The format the decoder surfaces are going to have. Some hardware decodes 12-bit video into P010 surfaces,
    // and a renderer which takes P010 but not P016 is connected with the right format then.
    DXGI_FORMAT nativeFormat = m_SurfaceFormat;
    if (pD3D11DecoderConfiguration && m_SurfaceFormat == DXGI_FORMAT_P016)
    {
        int probeLevel = 0;
        if (m_pAVCtx->codec_id == AV_CODEC_ID_HEVC)
        {
            int64_t value = 0;
            if (av_opt_get_int(m_pAVCtx->priv_data, "rext_profile", 0, &value) >= 0)
                probeLevel = (int)value;
        }

        GUID guidProbe = GUID_NULL;
        if (SUCCEEDED(FindVideoServiceConversion(m_pAVCtx->codec_id, m_pAVCtx->profile, probeLevel, m_SurfaceFormat,
                                                 &guidProbe)) &&
            m_bP016ToP010Fallback)
        {
            nativeFormat = DXGI_FORMAT_P010;
        }
    }

    // check if the connection supports native mode
    if (pD3D11DecoderConfiguration)
    {
        CMediaType mt = m_pCallback->GetOutputMediaType();
        if ((nativeFormat == DXGI_FORMAT_NV12 && mt.subtype != MEDIASUBTYPE_NV12) ||
            (nativeFormat == DXGI_FORMAT_P010 && mt.subtype != MEDIASUBTYPE_P010) ||
            (nativeFormat == DXGI_FORMAT_P016 && mt.subtype != MEDIASUBTYPE_P016) ||
            (nativeFormat == DXGI_FORMAT_AYUV && mt.subtype != MEDIASUBTYPE_AYUV) ||
            (nativeFormat == DXGI_FORMAT_Y410 && mt.subtype != MEDIASUBTYPE_Y410) ||
            (nativeFormat == DXGI_FORMAT_Y416 && mt.subtype != MEDIASUBTYPE_Y416) ||
            (nativeFormat == DXGI_FORMAT_YUY2 && mt.subtype != MEDIASUBTYPE_YUY2) ||
            (nativeFormat == DXGI_FORMAT_Y210 && mt.subtype != MEDIASUBTYPE_Y210) ||
            (nativeFormat == DXGI_FORMAT_Y216 && mt.subtype != MEDIASUBTYPE_Y216))
        {
            DbgLog((LOG_ERROR, 10, L"-> Connection is not the appropriate pixel format for D3D11 Native"));

            SafeRelease(&pD3D11DecoderConfiguration);
        }
    }

    // verify hardware support
    {
        int level = 0;
        if (m_pAVCtx->codec_id == AV_CODEC_ID_HEVC)
        {
            int64_t value = 0;
            if (av_opt_get_int(m_pAVCtx->priv_data, "rext_profile", 0, &value) >= 0)
                level = (int)value;
        }

        GUID guidConversion = GUID_NULL;
        hr = FindVideoServiceConversion(m_pAVCtx->codec_id, m_pAVCtx->profile, level, m_SurfaceFormat, &guidConversion);
        if (FAILED(hr))
        {
            goto fail;
        }

        // get decoder configuration
        D3D11_VIDEO_DECODER_DESC desc = {0};
        desc.Guid = guidConversion;
        desc.OutputFormat = m_SurfaceFormat;
        desc.SampleWidth = m_pAVCtx->coded_width;
        desc.SampleHeight = m_pAVCtx->coded_height;

        D3D11_VIDEO_DECODER_CONFIG decoder_config = {0};
        hr = FindDecoderConfiguration(&desc, &decoder_config);
        if (FAILED(hr))
        {
            goto fail;
        }

        // test creating a texture
        D3D11_TEXTURE2D_DESC texDesc = {0};
        texDesc.Width = m_pAVCtx->coded_width;
        texDesc.Height = m_pAVCtx->coded_height;
        texDesc.MipLevels = 1;
        texDesc.ArraySize = GetBufferCount();
        texDesc.Format = m_SurfaceFormat;
        texDesc.SampleDesc.Count = 1;
        texDesc.Usage = D3D11_USAGE_DEFAULT;
        texDesc.BindFlags = pDeviceContext->BindFlags;
        texDesc.MiscFlags = pDeviceContext->MiscFlags;

        hr = pD3D11Device->CreateTexture2D(&texDesc, nullptr, nullptr);
        if (FAILED(hr))
        {
            goto fail;
        }
    }

    // Notice the connected pin that we're sending D3D11 textures
    if (pD3D11DecoderConfiguration)
    {
        hr = pD3D11DecoderConfiguration->ActivateD3D11Decoding(pDeviceContext->device, pDeviceContext->device_context,
                                                               pDeviceContext->lock_ctx, 0);
        SafeRelease(&pD3D11DecoderConfiguration);

        m_bReadBackFallback = FAILED(hr);
    }
    else
    {
        m_bReadBackFallback = true;
    }

    // reset flags for read-back mode
    if (m_bReadBackFallback)
    {
        pDeviceContext->BindFlags = D3D11_BIND_DECODER;
        pDeviceContext->MiscFlags = 0;

        // lets the conversion shader read the surfaces directly, without it they are copied on the GPU first
        if (m_pSettings->GetHWAccelGPUConvert8Bit())
            pDeviceContext->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    }

    return S_OK;

fail:
    SafeRelease(&pD3D11DecoderConfiguration);
    return E_FAIL;
}

STDMETHODIMP CDecD3D11::BreakConnect()
{
    if (m_bReadBackFallback)
        return S_FALSE;

    // release any resources held by the core
    m_pCallback->ReleaseAllDXVAResources();

    // flush all buffers out of the decoder to ensure the allocator can be properly de-allocated
    if (m_pAVCtx && avcodec_is_open(m_pAVCtx))
        avcodec_flush_buffers(m_pAVCtx);

    return S_OK;
}

STDMETHODIMP CDecD3D11::InitDecoder(AVCodecID codec, const CMediaType *pmt, const MediaSideDataFFMpeg *pSideData)
{
    HRESULT hr = S_OK;
    DbgLog((LOG_TRACE, 10, L"CDecD3D11::InitDecoder(): Initializing D3D11 decoder"));

    // Destroy old decoder
    DestroyDecoder(false);

    // reset stream compatibility
    m_bFailHWDecode = false;

    m_DisplayDelay = D3D11_QUEUE_SURFACES;

    // Reduce display delay for DVD decoding for lower decode latency
    if (m_pCallback->GetDecodeFlags() & LAV_VIDEO_DEC_FLAG_DVD)
        m_DisplayDelay /= 2;

    // Initialize ffmpeg
    hr = CDecAvcodec::InitDecoder(codec, pmt, pSideData);
    if (FAILED(hr))
        return hr;

    if (check_dxva_codec_profile(m_pAVCtx, AV_PIX_FMT_D3D11))
    {
        DbgLog((LOG_TRACE, 10, L"-> Incompatible profile detected, falling back to software decoding"));
        return E_FAIL;
    }

    // initialize surface format to ensure the default media type is set properly
    m_SurfaceFormat = d3d11va_map_sw_to_hw_format(m_pAVCtx->sw_pix_fmt);
    m_dwSurfaceWidth = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_width);
    m_dwSurfaceHeight = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_height);

    return S_OK;
}

HRESULT CDecD3D11::AdditionaDecoderInit()
{
    AVD3D11VAContext *ctx = av_d3d11va_alloc_context();

    if (m_pDecoder)
    {
        FillHWContext(ctx);
    }

    m_pAVCtx->thread_count = 1;
    m_pAVCtx->thread_type = 0;
    m_pAVCtx->hwaccel_context = ctx;
    m_pAVCtx->get_format = get_d3d11_format;
    m_pAVCtx->get_buffer2 = get_d3d11_buffer;
    m_pAVCtx->opaque = this;

    m_pAVCtx->slice_flags |= SLICE_FLAG_ALLOW_FIELD;

    // disable error concealment in hwaccel mode, it doesn't work either way
    m_pAVCtx->error_concealment = 0;
    av_opt_set_int(m_pAVCtx, "enable_er", 0, AV_OPT_SEARCH_CHILDREN);

    return S_OK;
}

STDMETHODIMP CDecD3D11::FillHWContext(AVD3D11VAContext *ctx)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;

    ctx->decoder = m_pDecoder;
    ctx->video_context = pDeviceContext->video_context;
    ctx->cfg = &m_DecoderConfig;
    ctx->surface_count = m_nOutputViews;
    ctx->surface = m_pOutputViews;

    ctx->context_mutex = pDeviceContext->lock_ctx;

    ctx->workaround = 0;

    if (m_AdapterDesc.VendorId == VEND_ID_NVIDIA)
        ctx->workaround = FF_DXVA2_WORKAROUND_NVIDIA_HEVC_420P12;

    return S_OK;
}

STDMETHODIMP_(long) CDecD3D11::GetBufferCount(long *pMaxBuffers)
{
    long buffers = 0;

    // Native decoding should use 16 buffers to enable seamless codec changes
    if (!m_bReadBackFallback)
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

    if (m_bReadBackFallback)
    {
        buffers += m_DisplayDelay;

        // the deinterlacer keeps its reference frames
        if (IsHWDeintEnabled())
            buffers += D3D11_DEINT_PAST_FRAMES;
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

STDMETHODIMP CDecD3D11::FlushDisplayQueue(BOOL bDeliver)
{
    for (int i = 0; i < m_DisplayDelay; ++i)
    {
        if (m_FrameQueue[m_FrameQueuePosition])
        {
            if (bDeliver)
            {
                DeliverD3D11Frame(m_FrameQueue[m_FrameQueuePosition]);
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

STDMETHODIMP CDecD3D11::Flush()
{
    CDecAvcodec::Flush();

    // Flush display queue
    FlushDisplayQueue(FALSE);

    // the frames before a discontinuity are no reference for the ones after it
    ReleaseDeintHistory();

    return S_OK;
}

STDMETHODIMP CDecD3D11::EndOfStream()
{
    CDecAvcodec::EndOfStream();

    // Flush display queue
    FlushDisplayQueue(TRUE);

    return S_OK;
}

HRESULT CDecD3D11::PostDecode()
{
    if (m_bFailHWDecode)
    {
        DbgLog((LOG_TRACE, 10, L"::PostDecode(): HW Decoder failed, falling back to software decoding"));
        return E_FAIL;
    }
    return S_OK;
}

enum AVPixelFormat CDecD3D11::get_d3d11_format(struct AVCodecContext *s, const enum AVPixelFormat *pix_fmts)
{
    CDecD3D11 *pDec = (CDecD3D11 *)s->opaque;
    const enum AVPixelFormat *p;
    for (p = pix_fmts; *p != -1; p++)
    {
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(*p);

        if (!desc || !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
            break;

        if (*p == AV_PIX_FMT_D3D11)
        {
            HRESULT hr = pDec->ReInitD3D11Decoder(s);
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

int CDecD3D11::get_d3d11_buffer(struct AVCodecContext *c, AVFrame *frame, int flags)
{
    CDecD3D11 *pDec = (CDecD3D11 *)c->opaque;
    HRESULT hr = S_OK;

    if (frame->format != AV_PIX_FMT_D3D11)
    {
        DbgLog((LOG_ERROR, 10, L"D3D11 buffer request, but not D3D11 pixfmt"));
        pDec->m_bFailHWDecode = TRUE;
        return -1;
    }

    hr = pDec->ReInitD3D11Decoder(c);
    if (FAILED(hr))
    {
        pDec->m_bFailHWDecode = TRUE;
        return -1;
    }

    if (pDec->m_bReadBackFallback && pDec->m_pFramesCtx)
    {
        int ret = av_hwframe_get_buffer(pDec->m_pFramesCtx, frame, 0);
        frame->width = c->coded_width;
        frame->height = c->coded_height;
        return ret;
    }
    else if (pDec->m_bReadBackFallback == false && pDec->m_pAllocator)
    {
        IMediaSample *pSample = nullptr;
        hr = pDec->m_pAllocator->GetBuffer(&pSample, nullptr, nullptr, 0);
        if (SUCCEEDED(hr))
        {
            CD3D11MediaSample *pD3D11Sample = dynamic_cast<CD3D11MediaSample *>(pSample);

            // fill the frame from the sample, including a reference to the sample
            if (FAILED(pD3D11Sample->GetAVFrameBuffer(frame)))
            {
                pD3D11Sample->Release();
                return -1;
            }

            frame->width = c->coded_width;
            frame->height = c->coded_height;

            // the frame holds the sample now, can release the direct interface
            pD3D11Sample->Release();
            return 0;
        }
    }

    return -1;
}

STDMETHODIMP CDecD3D11::ReInitD3D11Decoder(AVCodecContext *c)
{
    HRESULT hr = S_OK;

    // Don't allow decoder creation during first init
    if (m_bInInit)
        return S_FALSE;

    // sanity check that we have a device
    if (m_pDevCtx == nullptr)
        return E_FAIL;

    // we need an allocator at this point
    if (m_bReadBackFallback == false && m_pAllocator == nullptr)
        return E_FAIL;

    DXGI_FORMAT surfaceFormatToTest = d3d11va_map_sw_to_hw_format(c->sw_pix_fmt);
    if (surfaceFormatToTest == DXGI_FORMAT_P016 && m_bP016ToP010Fallback)
        surfaceFormatToTest = DXGI_FORMAT_P010;

    if (m_pDecoder == nullptr || m_dwSurfaceWidth != dxva_align_dimensions(c->codec_id, c->coded_width) ||
        m_dwSurfaceHeight != dxva_align_dimensions(c->codec_id, c->coded_height) ||
        m_SurfaceFormat != surfaceFormatToTest)
    {
        AVD3D11VADeviceContext *pDeviceContext =
            (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;
        DbgLog((LOG_TRACE, 10, L"No D3D11 Decoder or image dimensions changed -> Re-Allocating resources"));

        // if we're not in readback mode, we need to flush all the frames
        if (m_bReadBackFallback == false)
            if (m_pDecoder)
                avcodec_flush_buffers(c);
            else
                FlushDisplayQueue(TRUE);

        pDeviceContext->lock(pDeviceContext->lock_ctx);
        hr = CreateD3D11Decoder();
        pDeviceContext->unlock(pDeviceContext->lock_ctx);
        if (FAILED(hr))
            return hr;

        // Update the frames context in the allocator
        if (m_bReadBackFallback == false)
        {
            // decommit the allocator
            m_pAllocator->Decommit();

            // verify we were able to decommit all its resources
            if (m_pAllocator->DecommitInProgress())
            {
                DbgLog((LOG_TRACE, 10, L"WARNING! D3D11 Allocator is still busy, trying to flush downstream"));
                m_pCallback->ReleaseAllDXVAResources();
                m_pCallback->GetOutputPin()->GetConnected()->BeginFlush();
                m_pCallback->GetOutputPin()->GetConnected()->EndFlush();
                if (m_pAllocator->DecommitInProgress())
                {
                    DbgLog(
                        (LOG_TRACE, 10, L"WARNING! Flush had no effect, decommit of the allocator still not complete"));
                    m_pAllocator->ForceDecommit();
                }
                else
                {
                    DbgLog((LOG_TRACE, 10, L"Flush was successful, decommit completed!"));
                }
            }

            // re-commit it to update its frame reference
            m_pAllocator->Commit();
        }
    }

    return S_OK;
}

STDMETHODIMP CDecD3D11::FindVideoServiceConversion(AVCodecID codec, int profile, int level, DXGI_FORMAT &surface_format,
                                                   GUID *input)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;
    HRESULT hr = S_OK;

    UINT nProfiles = pDeviceContext->video_device->GetVideoDecoderProfileCount();
    GUID *guid_list = (GUID *)av_malloc_array(nProfiles, sizeof(*guid_list));

    m_bP016ToP010Fallback = false;

    DbgLog((LOG_TRACE, 10, L"-> Enumerating supported D3D11 modes (count: %d)", nProfiles));
    for (UINT i = 0; i < nProfiles; i++)
    {
        hr = pDeviceContext->video_device->GetVideoDecoderProfile(i, &guid_list[i]);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"Error retrieving decoder profile"));
            av_free(guid_list);
            return hr;
        }

#ifdef DEBUG
        const dxva_mode_t *mode = get_dxva_mode_from_guid(&guid_list[i]);
        if (mode)
        {
            DbgLog((LOG_TRACE, 10, L"  -> %S", mode->name));
        }
        else
        {
            DbgLog((LOG_TRACE, 10, L"  -> Unknown GUID (%s)", WStringFromGUID(guid_list[i]).c_str()));
        }
#endif
    }

    /* Iterate over our priority list */
    for (unsigned i = 0; dxva_modes[i].name; i++)
    {
        const dxva_mode_t *mode = &dxva_modes[i];
        if (!check_dxva_mode_compatibility(mode, codec, profile, level, (surface_format == DXGI_FORMAT_NV12)))
            continue;

        BOOL supported = FALSE;
        for (UINT g = 0; !supported && g < nProfiles; g++)
        {
            supported = IsEqualGUID(*mode->guid, guid_list[g]);
        }
        if (!supported)
            continue;

        DbgLog((LOG_TRACE, 10, L"-> Trying to use '%S'", mode->name));
        hr = pDeviceContext->video_device->CheckVideoDecoderFormat(mode->guid, surface_format, &supported);
        // some high bitdepth decoders only accept P010, despite the memory layout otherwise being identical
        if (SUCCEEDED(hr) && !supported && surface_format == DXGI_FORMAT_P016)
        {
            hr = pDeviceContext->video_device->CheckVideoDecoderFormat(mode->guid, DXGI_FORMAT_P010, &supported);

            if (SUCCEEDED(hr) && supported)
            {
                surface_format = DXGI_FORMAT_P010;
                m_bP016ToP010Fallback = true;
            }
        }
        if (SUCCEEDED(hr) && supported)
        {
            *input = *mode->guid;

            av_free(guid_list);
            return S_OK;
        }
    }

    av_free(guid_list);
    return E_FAIL;
}

STDMETHODIMP CDecD3D11::FindDecoderConfiguration(const D3D11_VIDEO_DECODER_DESC *desc,
                                                 D3D11_VIDEO_DECODER_CONFIG *pConfig)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;
    HRESULT hr = S_OK;

    UINT nConfig = 0;
    hr = pDeviceContext->video_device->GetVideoDecoderConfigCount(desc, &nConfig);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"Unable to retrieve decoder configuration count"));
        return E_FAIL;
    }

    int best_score = -1;
    D3D11_VIDEO_DECODER_CONFIG best_config;
    for (UINT i = 0; i < nConfig; i++)
    {
        D3D11_VIDEO_DECODER_CONFIG config = {0};
        hr = pDeviceContext->video_device->GetVideoDecoderConfig(desc, i, &config);
        if (FAILED(hr))
            continue;

        DbgLog((LOG_ERROR, 10, "-> Configuration Record %d: ConfigBitstreamRaw = %d", i, config.ConfigBitstreamRaw));

        int score;
        if (config.ConfigBitstreamRaw == 1)
            score = 1;
        else if (m_pAVCtx->codec_id == AV_CODEC_ID_H264 && config.ConfigBitstreamRaw == 2)
            score = 2;
        else if (m_pAVCtx->codec_id == AV_CODEC_ID_VP9) // hack for broken AMD drivers
            score = 0;
        else
            continue;
        if (IsEqualGUID(config.guidConfigBitstreamEncryption, DXVA2_NoEncrypt))
            score += 16;
        if (score > best_score)
        {
            best_score = score;
            best_config = config;
        }
    }

    if (best_score < 0)
    {
        DbgLog((LOG_TRACE, 10, L"-> No matching configuration available"));
        return E_FAIL;
    }

    *pConfig = best_config;
    return S_OK;
}

STDMETHODIMP CDecD3D11::CreateD3D11Decoder()
{
    HRESULT hr = S_OK;
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;

    // release the old decoder, it needs to be re-created
    SafeRelease(&m_pDecoder);

    // find a decoder configuration
    GUID profileGUID = GUID_NULL;
    DXGI_FORMAT surface_format = d3d11va_map_sw_to_hw_format(m_pAVCtx->sw_pix_fmt);

    // codec sub-level
    int level = 0;
    if (m_pAVCtx->codec_id == AV_CODEC_ID_HEVC)
    {
        int64_t value = 0;
        if (av_opt_get_int(m_pAVCtx->priv_data, "rext_profile", 0, &value) >= 0)
            level = (int)value;
    }

    hr = FindVideoServiceConversion(m_pAVCtx->codec_id, m_pAVCtx->profile, level, surface_format, &profileGUID);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> No video service profile found"));
        return hr;
    }

    // get decoder configuration
    D3D11_VIDEO_DECODER_DESC desc = {0};
    desc.Guid = profileGUID;
    desc.OutputFormat = surface_format;
    desc.SampleWidth = m_pAVCtx->coded_width;
    desc.SampleHeight = m_pAVCtx->coded_height;

    D3D11_VIDEO_DECODER_CONFIG decoder_config = {0};
    hr = FindDecoderConfiguration(&desc, &decoder_config);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> No valid video decoder configuration found"));
        return hr;
    }

    m_DecoderConfig = decoder_config;

    // update surface properties
    m_dwSurfaceWidth = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_width);
    m_dwSurfaceHeight = dxva_align_dimensions(m_pAVCtx->codec_id, m_pAVCtx->coded_height);
    m_SurfaceFormat = surface_format;

    if (m_bReadBackFallback == false && m_pAllocator)
    {
        ALLOCATOR_PROPERTIES properties;
        hr = m_pAllocator->GetProperties(&properties);
        if (FAILED(hr))
            return hr;

        m_dwSurfaceCount = properties.cBuffers;
    }
    else
    {
        m_dwSurfaceCount = GetBufferCount();
    }

    // allocate a new frames context for the dimensions and format
    hr = AllocateFramesContext(m_dwSurfaceWidth, m_dwSurfaceHeight, m_SurfaceFormat, m_dwSurfaceCount,
                               &m_pFramesCtx);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Error allocating frames context"));
        return hr;
    }

    // release any old output views and allocate memory for the new ones
    if (m_pOutputViews)
    {
        for (int i = 0; i < m_nOutputViews; i++)
        {
            SafeRelease(&m_pOutputViews[i]);
        }
        av_freep(&m_pOutputViews);
    }

    m_pOutputViews = (ID3D11VideoDecoderOutputView **)av_calloc(m_dwSurfaceCount, sizeof(*m_pOutputViews));
    m_nOutputViews = m_dwSurfaceCount;

    // allocate output views for the frames
    AVD3D11VAFramesContext *pFramesContext = (AVD3D11VAFramesContext *)((AVHWFramesContext *)m_pFramesCtx->data)->hwctx;
    for (int i = 0; i < m_nOutputViews; i++)
    {
        D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC viewDesc = {0};
        viewDesc.DecodeProfile = profileGUID;
        viewDesc.ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D;
        viewDesc.Texture2D.ArraySlice = i;

        hr = pDeviceContext->video_device->CreateVideoDecoderOutputView(pFramesContext->texture, &viewDesc,
                                                                        &m_pOutputViews[i]);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Failed to create video decoder output views"));
            return E_FAIL;
        }
    }

    // flush textures to black
    if (surface_format == DXGI_FORMAT_NV12 || surface_format == DXGI_FORMAT_P010 || surface_format == DXGI_FORMAT_P016)
    {
        D3D11_FEATURE_DATA_D3D11_OPTIONS d3d11Options{};
        pDeviceContext->device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &d3d11Options,
                                                    sizeof(D3D11_FEATURE_DATA_D3D11_OPTIONS));

        // XXX: The ClearView path does not function properly on Intel GPUs for P010
        // Investigation has shown that contrary to the documentation, Intel transforms the color information,
        // instead of treating the values like integral floats, as required.
        ID3D11DeviceContext1 *pDeviceContext1 = nullptr;
        if (m_AdapterDesc.VendorId != VEND_ID_INTEL && d3d11Options.ClearView &&
            SUCCEEDED(hr = pDeviceContext->device_context->QueryInterface(&pDeviceContext1)))
        {
            for (int i = 0; i < m_nOutputViews; i++)
            {
                // clear the Luma channel to zero and Chroma channel to half
                // for both P010/P016, the full 16-bit range value needs to be used due to the nature of their memory layout
                float fChromaBlack = (surface_format == DXGI_FORMAT_NV12) ? 128.0f : 32768.0f;
                const FLOAT ClearYUV[4] = {0.0f, fChromaBlack, fChromaBlack, 0.0f};
                pDeviceContext1->ClearView(m_pOutputViews[i], ClearYUV, nullptr, 0);
            }
            SafeRelease(&pDeviceContext1);
        }
        else
        {
            D3D11_TEXTURE2D_DESC FlushTexDesc{};
            FlushTexDesc.Width = m_dwSurfaceWidth;
            FlushTexDesc.Height = m_dwSurfaceHeight;
            FlushTexDesc.MipLevels = 1;
            FlushTexDesc.ArraySize = 1;
            FlushTexDesc.Format = surface_format;
            FlushTexDesc.SampleDesc.Count = 1;
            FlushTexDesc.Usage = D3D11_USAGE_DEFAULT;
            FlushTexDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
            FlushTexDesc.CPUAccessFlags = 0;
            FlushTexDesc.MiscFlags = 0;

            ID3D11Texture2D *pFlushTexture = NULL;
            if (SUCCEEDED(pDeviceContext->device->CreateTexture2D(&FlushTexDesc, NULL, &pFlushTexture)))
            {
                D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
                rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                rtvDesc.Format = surface_format;

                ID3D11RenderTargetView *pRTV = nullptr;

                // clear the Luma channel to zero
                rtvDesc.Format = (surface_format == DXGI_FORMAT_NV12) ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM;
                if (SUCCEEDED(hr = pDeviceContext->device->CreateRenderTargetView(pFlushTexture, &rtvDesc, &pRTV)))
                {
                    const FLOAT ClearYUV[4] = { 0.0f };
                    pDeviceContext->device_context->ClearRenderTargetView(pRTV, ClearYUV);
                    SafeRelease(&pRTV);
                }

                // clear the Chroma channel to half
                rtvDesc.Format = (surface_format == DXGI_FORMAT_NV12) ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R16G16_UNORM;
                if (SUCCEEDED(hr = pDeviceContext->device->CreateRenderTargetView(pFlushTexture, &rtvDesc, &pRTV)))
                {
                    const FLOAT ClearYUV[4] = { 0.5f, 0.5f, 0.0f, 0.0f };
                    pDeviceContext->device_context->ClearRenderTargetView(pRTV, ClearYUV);
                    SafeRelease(&pRTV);
                }

                // update all surfaces with the flush color
                for (unsigned i = 0; i < m_dwSurfaceCount; i++)
                {
                    pDeviceContext->device_context->CopySubresourceRegion(pFramesContext->texture, i, 0, 0, 0,
                                                                          pFlushTexture, 0, NULL);
                }
                SafeRelease(&pFlushTexture);
            }
        }

        // flush all pending work
        pDeviceContext->device_context->Flush();
    }

    // create the decoder
    hr = pDeviceContext->video_device->CreateVideoDecoder(&desc, &decoder_config, &m_pDecoder);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Failed to create video decoder object"));
        return E_FAIL;
    }

    FillHWContext((AVD3D11VAContext *)m_pAVCtx->hwaccel_context);

    return S_OK;
}

static AVPixelFormat s_GetAVD3D11PixelFormat(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_NV12: return AV_PIX_FMT_NV12;
    case DXGI_FORMAT_P010: return AV_PIX_FMT_P010;
    case DXGI_FORMAT_P016: return AV_PIX_FMT_P016;

    case DXGI_FORMAT_YUY2: return AV_PIX_FMT_YUYV422;
    case DXGI_FORMAT_Y210: return AV_PIX_FMT_Y210;
    case DXGI_FORMAT_Y216: return AV_PIX_FMT_Y216;

    case DXGI_FORMAT_AYUV: return AV_PIX_FMT_VUYX;
    case DXGI_FORMAT_Y410: return AV_PIX_FMT_XV30;
    case DXGI_FORMAT_Y416: return AV_PIX_FMT_XV48;
    }

    ASSERT(0);
    return AV_PIX_FMT_NV12;
}

STDMETHODIMP CDecD3D11::AllocateFramesContext(int width, int height, DXGI_FORMAT format, int nSurfaces,
                                              AVBufferRef **ppFramesCtx)
{
    ASSERT(m_pAVCtx);
    ASSERT(m_pDevCtx);
    ASSERT(ppFramesCtx);

    // unref any old buffer
    av_buffer_unref(ppFramesCtx);
    DestroyDeinterlacer();
    DestroyShaderConverter();
    m_bDeintFailed = FALSE;
    m_bConvertFailed = FALSE;
    m_bShaderFailed = FALSE;
    ReleaseStagingPool();

    // allocate a new frames context for the device context
    *ppFramesCtx = av_hwframe_ctx_alloc(m_pDevCtx);
    if (*ppFramesCtx == nullptr)
        return E_OUTOFMEMORY;

    AVHWFramesContext *pFrames = (AVHWFramesContext *)(*ppFramesCtx)->data;
    pFrames->format = AV_PIX_FMT_D3D11;
    pFrames->sw_format = s_GetAVD3D11PixelFormat(format);
    pFrames->width = width;
    pFrames->height = height;
    pFrames->initial_pool_size = nSurfaces;

    int ret = av_hwframe_ctx_init(*ppFramesCtx);
    if (ret < 0)
    {
        av_buffer_unref(ppFramesCtx);
        return E_FAIL;
    }

    return S_OK;
}

HRESULT CDecD3D11::HandleDXVA2Frame(LAVFrame *pFrame)
{
    if (pFrame->flags & LAV_FRAME_FLAG_FLUSH)
    {
        if (m_bReadBackFallback)
        {
            FlushDisplayQueue(TRUE);
        }
        Deliver(pFrame);
        return S_OK;
    }

    ASSERT(pFrame->format == LAVPixFmt_D3D11);

    if (m_bReadBackFallback == false)
    {
        DeliverD3D11Frame(pFrame);
        return S_OK;
    }

    // Hardware deinterlacing turns an interlaced frame into one or two progressive frames, which are
    // already being read back. If it is not possible, the frame is passed on unchanged.
    LAVFrame *pSecondField = nullptr;
    if ((pFrame->interlaced && IsHWDeintEnabled()) || IsHWConvertEnabled())
        ProcessFrame(pFrame, &pSecondField);
    else
        ReleaseDeintHistory();

    QueueD3D11Frame(pFrame);
    if (pSecondField)
        QueueD3D11Frame(pSecondField);

    return S_OK;
}

HRESULT CDecD3D11::QueueD3D11Frame(LAVFrame *pFrame)
{
    if (m_DisplayDelay == 0)
        return DeliverD3D11Frame(pFrame);

    // Pipelined copy-back: start the GPU->staging copy right away, so it has completed
    // by the time the frame leaves the display queue. If no staging texture is available,
    // the frame stays a hardware frame and is read back at delivery time as before.
    if (m_bDirect && !pFrame->direct)
        StartD3D11ReadbackDirect(pFrame);

    LAVFrame *pQueuedFrame = m_FrameQueue[m_FrameQueuePosition];
    m_FrameQueue[m_FrameQueuePosition] = pFrame;

    m_FrameQueuePosition = (m_FrameQueuePosition + 1) % m_DisplayDelay;

    if (pQueuedFrame)
        DeliverD3D11Frame(pQueuedFrame);

    return S_OK;
}

HRESULT CDecD3D11::DeliverD3D11Frame(LAVFrame *pFrame)
{
    if (m_bReadBackFallback)
    {
        if (pFrame->direct)
            Deliver(pFrame); // readback already issued when the frame was queued
        else if (m_bDirect)
            DeliverD3D11ReadbackDirect(pFrame);
        else
            DeliverD3D11Readback(pFrame);
    }
    else
    {
        AVFrame *pAVFrame = (AVFrame *)pFrame->priv_data;
        pFrame->data[0] = pAVFrame->data[3];
        pFrame->data[1] = pFrame->data[2] = pFrame->data[3] = nullptr;

        GetPixelFormat(&pFrame->format, &pFrame->bpp, &pFrame->sw_format);

        Deliver(pFrame);
    }

    return S_OK;
}

HRESULT CDecD3D11::DeliverD3D11Readback(LAVFrame *pFrame)
{
    AVFrame *src = (AVFrame *)pFrame->priv_data;
    AVFrame *dst = av_frame_alloc();

    int ret = av_hwframe_transfer_data(dst, src, 0);
    if (ret < 0)
    {
        ReleaseFrame(&pFrame);
        av_frame_free(&dst);
        return E_FAIL;
    }

    // free the source frame
    av_frame_free(&src);

    // and store the dst frame in LAVFrame
    pFrame->priv_data = dst;
    GetPixelFormat(&pFrame->format, &pFrame->bpp, &pFrame->sw_format);

    ASSERT(getFFPixelFormatFromLAV(pFrame->format, pFrame->bpp) == dst->format);

    for (int i = 0; i < 4; i++)
    {
        pFrame->data[i] = dst->data[i];
        pFrame->stride[i] = dst->linesize[i];
    }

    return Deliver(pFrame);
}

struct D3D11DirectPrivate
{
    AVBufferRef *pDeviceContex;
    AVBufferRef *pStagingBuffer; // pool buffer owning pStagingTexture
    ID3D11Texture2D *pStagingTexture;
};

static bool d3d11_direct_lock(LAVFrame *pFrame, LAVDirectBuffer *pBuffer)
{
    D3D11DirectPrivate *c = (D3D11DirectPrivate *)pFrame->priv_data;
    AVD3D11VADeviceContext *pDeviceContext =
        (AVD3D11VADeviceContext *)((AVHWDeviceContext *)c->pDeviceContex->data)->hwctx;
    D3D11_TEXTURE2D_DESC desc;
    D3D11_MAPPED_SUBRESOURCE map;

    ASSERT(pFrame && pBuffer);

    c->pStagingTexture->GetDesc(&desc);

    // map, this waits for the copy issued in StartD3D11ReadbackDirect to finish (if it has not already)
    pDeviceContext->lock(pDeviceContext->lock_ctx);
    HRESULT hr = pDeviceContext->device_context->Map(c->pStagingTexture, 0, D3D11_MAP_READ, 0, &map);

    // Only the Map/Unmap calls on the immediate context need to be serialized. The mapped pointer of a
    // staging texture stays valid until Unmap, and no GPU work targets this texture while it is mapped,
    // so the lock is not held while the CPU copies the frame. This lets the decoder keep submitting
    // work in the meantime, instead of stalling for the duration of the copy.
    pDeviceContext->unlock(pDeviceContext->lock_ctx);

    if (FAILED(hr))
        return false;

    pBuffer->Width = desc.Width;
    pBuffer->Height = desc.Height;

    pBuffer->data[0] = (BYTE *)map.pData;
    pBuffer->stride[0] = map.RowPitch;

    // semi-packed formats have a second plane
    if (desc.Format == DXGI_FORMAT_NV12 || desc.Format == DXGI_FORMAT_P010 || desc.Format == DXGI_FORMAT_P016)
    {
        pBuffer->data[1] = pBuffer->data[0] + desc.Height * map.RowPitch;
        pBuffer->stride[1] = map.RowPitch;
    }

    return true;
}

static void d3d11_direct_unlock(LAVFrame *pFrame)
{
    D3D11DirectPrivate *c = (D3D11DirectPrivate *)pFrame->priv_data;
    AVD3D11VADeviceContext *pDeviceContext =
        (AVD3D11VADeviceContext *)((AVHWDeviceContext *)c->pDeviceContex->data)->hwctx;

    pDeviceContext->lock(pDeviceContext->lock_ctx);
    pDeviceContext->device_context->Unmap(c->pStagingTexture, 0);
    pDeviceContext->unlock(pDeviceContext->lock_ctx);
}

static void d3d11_direct_free(LAVFrame *pFrame)
{
    D3D11DirectPrivate *c = (D3D11DirectPrivate *)pFrame->priv_data;
    // the texture goes last: returning it can free the pool, which holds on to the libraries of the device
    av_buffer_unref(&c->pDeviceContex);
    av_buffer_unref(&c->pStagingBuffer); // returns the texture to its pool
    delete c;
}

/*
 * Staging texture pool for the direct copy-back path.
 *
 * Every frame in the display queue holds its own staging texture, so the GPU copy of a frame can
 * run while it waits in the queue. Textures are handed out through an AVBufferPool: a texture returns
 * to the pool when the frame using it is freed (on whatever thread that happens), and the pool and
 * its textures are destroyed once the decoder has released the pool and the last frame is gone.
 */
struct D3D11StagingPoolCtx
{
    AVBufferRef *pDeviceCtx;
    D3D11_TEXTURE2D_DESC desc;
    int nTextures; // only accessed from the pool allocator, which runs under the pool lock

    // The decoder frees the libraries when it is destroyed, but the textures can be around for longer than
    // that: with zero-copy output they are up to the filters downstream. The pool is the last to go, and it
    // keeps the libraries loaded until then.
    HMODULE hD3D11Lib;
    HMODULE hDXGILib;
};

static void d3d11_staging_texture_free(void *opaque, uint8_t *data)
{
    ((ID3D11Texture2D *)data)->Release();
}

static AVBufferRef *d3d11_staging_texture_alloc(void *opaque, size_t size)
{
    D3D11StagingPoolCtx *ctx = (D3D11StagingPoolCtx *)opaque;
    AVD3D11VADeviceContext *pDeviceContext =
        (AVD3D11VADeviceContext *)((AVHWDeviceContext *)ctx->pDeviceCtx->data)->hwctx;

    // bound the memory kept by the pool; when exhausted, the caller creates a texture of its own
    if (ctx->nTextures >= D3D11_STAGING_POOL_MAX)
        return nullptr;

    ID3D11Texture2D *pTexture = nullptr;
    HRESULT hr = pDeviceContext->device->CreateTexture2D(&ctx->desc, nullptr, &pTexture);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Creation of a staging texture failed with hr: %X", hr));
        return nullptr;
    }

    AVBufferRef *pBuffer = av_buffer_create((uint8_t *)pTexture, size, d3d11_staging_texture_free, nullptr, 0);
    if (pBuffer == nullptr)
    {
        pTexture->Release();
        return nullptr;
    }

    ctx->nTextures++;
    return pBuffer;
}

static void d3d11_staging_pool_free(void *opaque)
{
    D3D11StagingPoolCtx *ctx = (D3D11StagingPoolCtx *)opaque;
    av_buffer_unref(&ctx->pDeviceCtx);

    // nothing of the device is used past this point
    if (ctx->hD3D11Lib)
        FreeLibrary(ctx->hD3D11Lib);
    if (ctx->hDXGILib)
        FreeLibrary(ctx->hDXGILib);
    delete ctx;
}

// A staging texture which is not part of the pool. It is freed when the frame using it is.
struct D3D11UnpooledTexture
{
    AVBufferRef *pDeviceCtx;
    HMODULE hD3D11Lib;
    HMODULE hDXGILib;
};

static void d3d11_unpooled_texture_free(void *opaque, uint8_t *data)
{
    D3D11UnpooledTexture *ctx = (D3D11UnpooledTexture *)opaque;
    ((ID3D11Texture2D *)data)->Release();
    av_buffer_unref(&ctx->pDeviceCtx);

    // nothing of the device is used past this point
    if (ctx->hD3D11Lib)
        FreeLibrary(ctx->hD3D11Lib);
    if (ctx->hDXGILib)
        FreeLibrary(ctx->hDXGILib);
    delete ctx;
}

static AVBufferRef *d3d11_unpooled_texture_alloc(AVBufferRef *pDevCtx, const D3D11_TEXTURE2D_DESC &videoTexDesc)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)pDevCtx->data)->hwctx;

    D3D11_TEXTURE2D_DESC desc = videoTexDesc;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    D3D11UnpooledTexture *ctx = new D3D11UnpooledTexture();
    ctx->pDeviceCtx = av_buffer_ref(pDevCtx);
    if (ctx->pDeviceCtx == nullptr)
    {
        delete ctx;
        return nullptr;
    }
    ctx->hD3D11Lib = LoadLibrary(L"d3d11.dll");
    ctx->hDXGILib = LoadLibrary(L"dxgi.dll");

    ID3D11Texture2D *pTexture = nullptr;
    AVBufferRef *pBuffer = nullptr;
    if (SUCCEEDED(pDeviceContext->device->CreateTexture2D(&desc, nullptr, &pTexture)))
        pBuffer = av_buffer_create((uint8_t *)pTexture, sizeof(ID3D11Texture2D *), d3d11_unpooled_texture_free, ctx, 0);

    if (pBuffer == nullptr)
    {
        SafeRelease(&pTexture);
        av_buffer_unref(&ctx->pDeviceCtx);
        if (ctx->hD3D11Lib)
            FreeLibrary(ctx->hD3D11Lib);
        if (ctx->hDXGILib)
            FreeLibrary(ctx->hDXGILib);
        delete ctx;
    }

    return pBuffer;
}

void CDecD3D11::ReleaseStagingPool()
{
    // textures still used by frames stay valid, the pool is freed when the last one is returned
    av_buffer_pool_uninit(&m_pStagingPool);
}

HRESULT CDecD3D11::AcquireStagingTexture(const D3D11_TEXTURE2D_DESC &videoTexDesc, AVBufferRef **ppBuffer)
{
    *ppBuffer = nullptr;

    // the pool only serves one texture format, re-create it when the video format changes
    if (m_pStagingPool &&
        (m_StagingTexDesc.Width != videoTexDesc.Width || m_StagingTexDesc.Height != videoTexDesc.Height ||
         m_StagingTexDesc.Format != videoTexDesc.Format))
        ReleaseStagingPool();

    if (m_pStagingPool == nullptr)
    {
        D3D11StagingPoolCtx *ctx = new D3D11StagingPoolCtx();
        ctx->desc = videoTexDesc;
        ctx->desc.MipLevels = 1;
        ctx->desc.ArraySize = 1;
        ctx->desc.Usage = D3D11_USAGE_STAGING;
        ctx->desc.BindFlags = 0;
        ctx->desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ctx->desc.MiscFlags = 0;
        ctx->pDeviceCtx = av_buffer_ref(m_pDevCtx);
        if (ctx->pDeviceCtx == nullptr)
        {
            delete ctx;
            return E_OUTOFMEMORY;
        }
        ctx->hD3D11Lib = LoadLibrary(L"d3d11.dll");
        ctx->hDXGILib = LoadLibrary(L"dxgi.dll");

        m_pStagingPool =
            av_buffer_pool_init2(sizeof(ID3D11Texture2D *), ctx, d3d11_staging_texture_alloc, d3d11_staging_pool_free);
        if (m_pStagingPool == nullptr)
        {
            d3d11_staging_pool_free(ctx);
            return E_OUTOFMEMORY;
        }

        m_StagingTexDesc = videoTexDesc;
    }

    *ppBuffer = av_buffer_pool_get(m_pStagingPool);

    // The pool is exhausted when filters downstream hold on to many frames (zero-copy output). This is not a
    // reason to fail: the frame gets a texture of its own then, the number of which is bound by the number of
    // samples the allocator downstream hands out.
    if (*ppBuffer == nullptr)
        *ppBuffer = d3d11_unpooled_texture_alloc(m_pDevCtx, videoTexDesc);

    return *ppBuffer ? S_OK : E_OUTOFMEMORY;
}

// Issue the GPU copy of a decoded surface into a staging texture and turn the frame into a
// "direct" frame referencing it. The frame is NOT delivered here: when called at queue entry,
// the copy runs on the GPU while the frame waits in the display queue, so the later Map() in
// d3d11_direct_lock does not stall the pipeline. The decoder surface is released immediately.
// On failure the frame is left untouched (still a hardware frame).
HRESULT CDecD3D11::StartD3D11ReadbackDirect(LAVFrame *pFrame)
{
    AVFrame *src = (AVFrame *)pFrame->priv_data;

    HRESULT hr = ReadbackTextureDirect(pFrame, (ID3D11Texture2D *)src->data[0], (UINT)(intptr_t)src->data[1]);
    if (FAILED(hr))
        return hr;

    // the frame references the staging texture now, the decoder surface is no longer needed
    av_frame_free(&src);

    return S_OK;
}

// Issue the GPU copy of one texture subresource into a staging texture, and make the frame a "direct"
// frame referencing it. The previous private data of the frame is not freed, this is up to the caller.
// On failure the frame is left untouched.
HRESULT CDecD3D11::ReadbackTextureDirect(LAVFrame *pFrame, ID3D11Texture2D *pTexture, UINT nSubresource)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;

    D3D11_TEXTURE2D_DESC videoTexDesc{};
    pTexture->GetDesc(&videoTexDesc);

    // For zero-copy output the staging texture has to be the picture and nothing else, so only the picture is
    // read back, without the padding of the decoder surfaces.
    D3D11_BOX box = {0, 0, 0, videoTexDesc.Width, videoTexDesc.Height, 1};
    if (m_pSettings->GetHWAccelZeroCopyOutput() && pFrame->width > 0 && pFrame->height > 0)
    {
        box.right = min(videoTexDesc.Width, (UINT)FFALIGN(pFrame->width, 2));
        box.bottom = min(videoTexDesc.Height, (UINT)FFALIGN(pFrame->height, 2));
    }
    const bool bCropped = (box.right != videoTexDesc.Width || box.bottom != videoTexDesc.Height);
    videoTexDesc.Width = box.right;
    videoTexDesc.Height = box.bottom;

    AVBufferRef *pStagingBuffer = nullptr;
    HRESULT hr = AcquireStagingTexture(videoTexDesc, &pStagingBuffer);
    if (FAILED(hr))
        return hr;

    D3D11DirectPrivate *c = new D3D11DirectPrivate;
    c->pDeviceContex = av_buffer_ref(m_pDevCtx);
    c->pStagingBuffer = pStagingBuffer;
    c->pStagingTexture = (ID3D11Texture2D *)pStagingBuffer->data;
    if (c->pDeviceContex == nullptr)
    {
        av_buffer_unref(&c->pStagingBuffer);
        delete c;
        return E_OUTOFMEMORY;
    }

    pDeviceContext->lock(pDeviceContext->lock_ctx);
    pDeviceContext->device_context->CopySubresourceRegion(c->pStagingTexture, 0, 0, 0, 0, pTexture, nSubresource,
                                                          bCropped ? &box : nullptr);
    // submit the copy right away, so the GPU executes it while the frame is queued
    pDeviceContext->device_context->Flush();
    pDeviceContext->unlock(pDeviceContext->lock_ctx);

    pFrame->priv_data = c;
    pFrame->destruct = d3d11_direct_free;

    GetPixelFormat(&pFrame->format, &pFrame->bpp, &pFrame->sw_format);

    pFrame->direct = true;
    pFrame->direct_lock = d3d11_direct_lock;
    pFrame->direct_unlock = d3d11_direct_unlock;

    // the staging texture is all the frame needs, and it keeps the device alive on its own
    pFrame->flags |= LAV_FRAME_FLAG_DIRECT_DETACHED;

    return S_OK;
}

HRESULT CDecD3D11::DeliverD3D11ReadbackDirect(LAVFrame *pFrame)
{
    // copy was not started at queue entry (or could not be), do it now
    if (FAILED(StartD3D11ReadbackDirect(pFrame)))
        return DeliverD3D11Readback(pFrame);

    return Deliver(pFrame);
}

/*
 * Hardware deinterlacing for the copy-back path.
 *
 * Interlaced frames are run through the D3D11 video processor before they are read back. The processor
 * renders into one intermediate texture, which is then copied into the staging texture of the frame
 * like a decoder surface would be. The GPU executes these commands in order, so the intermediate
 * texture can be re-used for the next frame right away.
 *
 * In native mode the frames never leave the GPU, and deinterlacing is up to the renderer.
 */
BOOL CDecD3D11::IsHWDeintEnabled()
{
    return m_bReadBackFallback && !m_bDeintFailed && m_pSettings->GetHWAccelDeintMode() != HWDeintMode_Weave;
}

// Frames with more than 8 bits are converted to NV12 by the GPU before they are read back
BOOL CDecD3D11::IsHWConvertEnabled()
{
    return m_bReadBackFallback && !m_bConvertFailed && m_pSettings->GetHWAccelGPUConvert8Bit() &&
           (m_SurfaceFormat == DXGI_FORMAT_P010 || m_SurfaceFormat == DXGI_FORMAT_P016);
}

DXGI_FORMAT CDecD3D11::GetReadbackFormat()
{
    return IsHWConvertEnabled() ? DXGI_FORMAT_NV12 : m_SurfaceFormat;
}

STDMETHODIMP_(BOOL) CDecD3D11::IsInterlaced(BOOL bAllowGuess)
{
    // all frames are delivered progressive
    if (IsHWDeintEnabled())
        return FALSE;

    return __super::IsInterlaced(bAllowGuess);
}

void CDecD3D11::ReleaseDeintHistory()
{
    for (int i = 0; i < D3D11_DEINT_PAST_FRAMES; i++)
        av_frame_free(&m_pDeintPastFrames[i]);
}

void CDecD3D11::DestroyDeinterlacer()
{
    ReleaseDeintHistory();

    if (m_pDeintInputViews)
    {
        for (UINT i = 0; i < m_nDeintInputViews; i++)
            SafeRelease(&m_pDeintInputViews[i]);
        av_freep(&m_pDeintInputViews);
    }
    m_nDeintInputViews = 0;
    SafeRelease(&m_pDeintInputTexture);

    SafeRelease(&m_pDeintOutputView);
    SafeRelease(&m_pDeintTexture);
    SafeRelease(&m_pDeintProcessor);
    SafeRelease(&m_pDeintEnum);
}

HRESULT CDecD3D11::CreateDeinterlacer(const D3D11_TEXTURE2D_DESC &videoTexDesc, DXGI_FORMAT outputFormat,
                                      UINT outputWidth, UINT outputHeight, BOOL bDoubleRate,
                                      REFERENCE_TIME rtFrameDuration)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;
    HRESULT hr = S_OK;

    DestroyDeinterlacer();

    DbgLog((LOG_TRACE, 10, L"CDecD3D11::CreateDeinterlacer(): %ux%u, format %d, frame per field: %d",
            videoTexDesc.Width, videoTexDesc.Height, videoTexDesc.Format, bDoubleRate));

    if (pDeviceContext->video_device == nullptr || pDeviceContext->video_context == nullptr)
        return E_NOINTERFACE;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc{};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST;
    contentDesc.InputFrameRate.Numerator = 10000000;
    contentDesc.InputFrameRate.Denominator = rtFrameDuration > 0 ? (UINT)rtFrameDuration : 400000;
    contentDesc.InputWidth = videoTexDesc.Width;
    contentDesc.InputHeight = videoTexDesc.Height;
    contentDesc.OutputFrameRate = contentDesc.InputFrameRate;
    if (bDoubleRate)
        contentDesc.OutputFrameRate.Numerator *= 2;
    contentDesc.OutputWidth = outputWidth;
    contentDesc.OutputHeight = outputHeight;
    contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    hr = pDeviceContext->video_device->CreateVideoProcessorEnumerator(&contentDesc, &m_pDeintEnum);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Creating the video processor enumerator failed with hr: %X", hr));
        goto fail;
    }

    // the processor has to read the format of the decoder surfaces and write the format which is read back
    {
        UINT inputFlags = 0, outputFlags = 0;
        hr = m_pDeintEnum->CheckVideoProcessorFormat(videoTexDesc.Format, &inputFlags);
        if (SUCCEEDED(hr))
            hr = m_pDeintEnum->CheckVideoProcessorFormat(outputFormat, &outputFlags);
        if (FAILED(hr) || !(inputFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) ||
            !(outputFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))
        {
            DbgLog((LOG_ERROR, 10, L"-> The video processor does not support the formats (flags: %X, %X)", inputFlags,
                    outputFlags));
            hr = E_FAIL;
            goto fail;
        }
    }

    // select the best deinterlacing method offered
    {
        D3D11_VIDEO_PROCESSOR_CAPS caps{};
        hr = m_pDeintEnum->GetVideoProcessorCaps(&caps);
        if (FAILED(hr))
            goto fail;

        static const UINT deintCaps[] = {D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_MOTION_COMPENSATION,
                                         D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE,
                                         D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BOB,
                                         D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BLEND};

        int nBestRank = countof(deintCaps);
        UINT nBestIndex = 0, nBestPastFrames = 0;
        for (UINT i = 0; i < caps.RateConversionCapsCount; i++)
        {
            D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS rateCaps{};
            if (FAILED(m_pDeintEnum->GetVideoProcessorRateConversionCaps(i, &rateCaps)))
                continue;

            DbgLog((LOG_TRACE, 10, L"-> Rate conversion %u: caps %X, past frames: %u, future frames: %u", i,
                    rateCaps.ProcessorCaps, rateCaps.PastFrames, rateCaps.FutureFrames));

            for (int rank = 0; rank < nBestRank; rank++)
            {
                if (rateCaps.ProcessorCaps & deintCaps[rank])
                {
                    nBestRank = rank;
                    nBestIndex = i;
                    nBestPastFrames = rateCaps.PastFrames;
                    break;
                }
            }
        }

        // without deinterlacing the processor can still convert the format
        m_bDeintAvailable = (nBestRank != countof(deintCaps));
        if (!m_bDeintAvailable)
        {
            DbgLog((LOG_ERROR, 10, L"-> The video processor does not offer deinterlacing"));
            if (outputFormat == videoTexDesc.Format)
            {
                hr = E_FAIL;
                goto fail;
            }
        }

        DbgLog((LOG_TRACE, 10, L"-> Using rate conversion %u", nBestIndex));

        hr = pDeviceContext->video_device->CreateVideoProcessor(m_pDeintEnum, nBestIndex, &m_pDeintProcessor);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Creating the video processor failed with hr: %X", hr));
            goto fail;
        }

        m_nDeintPastFrames = min(nBestPastFrames, (UINT)D3D11_DEINT_PAST_FRAMES);
    }

    // texture the processor renders into
    {
        D3D11_TEXTURE2D_DESC texDesc{};
        texDesc.Width = outputWidth;
        texDesc.Height = outputHeight;
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = outputFormat;
        texDesc.SampleDesc.Count = 1;
        texDesc.Usage = D3D11_USAGE_DEFAULT;
        texDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
        // a result which still has more than 8 bits can be the input of the conversion shader
        if (outputFormat == DXGI_FORMAT_P010 || outputFormat == DXGI_FORMAT_P016)
            texDesc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;

        hr = pDeviceContext->device->CreateTexture2D(&texDesc, nullptr, &m_pDeintTexture);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Creating the output texture failed with hr: %X", hr));
            goto fail;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC viewDesc{};
        viewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;

        hr = pDeviceContext->video_device->CreateVideoProcessorOutputView(m_pDeintTexture, m_pDeintEnum, &viewDesc,
                                                                          &m_pDeintOutputView);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Creating the output view failed with hr: %X", hr));
            goto fail;
        }
    }

    // The frames are only deinterlaced, everything else has to pass through unchanged: no scaling,
    // no driver "enhancements", and the same color space on both sides so the samples are not converted.
    {
        // the output is the top left part of the surfaces, which is all of them unless they are cropped
        RECT rect = {0, 0, (LONG)outputWidth, (LONG)outputHeight};
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE colorSpace{};
        colorSpace.YCbCr_Matrix = 1;
        colorSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;

        ID3D11VideoContext *pVideoContext = pDeviceContext->video_context;

        pDeviceContext->lock(pDeviceContext->lock_ctx);
        pVideoContext->VideoProcessorSetStreamAutoProcessingMode(m_pDeintProcessor, 0, FALSE);
        pVideoContext->VideoProcessorSetStreamSourceRect(m_pDeintProcessor, 0, TRUE, &rect);
        pVideoContext->VideoProcessorSetStreamDestRect(m_pDeintProcessor, 0, TRUE, &rect);
        pVideoContext->VideoProcessorSetOutputTargetRect(m_pDeintProcessor, TRUE, &rect);
        pVideoContext->VideoProcessorSetStreamColorSpace(m_pDeintProcessor, 0, &colorSpace);
        pVideoContext->VideoProcessorSetOutputColorSpace(m_pDeintProcessor, &colorSpace);
        pDeviceContext->unlock(pDeviceContext->lock_ctx);
    }

    m_DeintTexDesc = videoTexDesc;
    m_DeintOutputFormat = outputFormat;
    m_DeintOutputWidth = outputWidth;
    m_DeintOutputHeight = outputHeight;
    m_bDeintDoubleRate = bDoubleRate;
    m_nDeintFrameCounter = 0;

    return S_OK;

fail:
    DestroyDeinterlacer();
    return hr;
}

/*
 * Conversion to 8-bit with a pixel shader, for the copy-back path.
 *
 * The video processor can convert P010 to NV12 as well, but how it does that is up to the driver: it rescales
 * the range of the values instead of dropping bits, and it does not dither. The shader does what the software
 * conversion does, see d3d11/ConvertShader.hlsl. It is used whenever the device can do it, the video processor
 * is the fallback, and it still does the deinterlacing (in the format of the surfaces, ahead of the shader).
 *
 * All drawing state of the immediate context is set for every frame, nothing else draws with it.
 */
struct D3D11ConvertConstants
{
    float fCodeScale;
    float fCodeMax;
    float fTargetScale;
    float fDitherAmount;
    int32_t ThresholdPos0[2];
    int32_t ThresholdPos1[2];
    int32_t ThresholdMask[2];
    int32_t Reserved[2];
};

BOOL CDecD3D11::IsShaderConvertEnabled()
{
    return IsHWConvertEnabled() && !m_bShaderFailed;
}

void CDecD3D11::ReleaseShaderInputViews()
{
    if (m_pConvInputViews)
    {
        for (UINT i = 0; i < m_nConvInputViews; i++)
            SafeRelease(&m_pConvInputViews[i]);
        av_freep(&m_pConvInputViews);
    }
    m_nConvInputViews = 0;
    SafeRelease(&m_pConvInputTexture);
}

void CDecD3D11::DestroyShaderConverter()
{
    ReleaseShaderInputViews();
    SafeRelease(&m_pConvCopyTexture);

    SafeRelease(&m_pConvTargetViews[0]);
    SafeRelease(&m_pConvTargetViews[1]);
    SafeRelease(&m_pConvTarget);

    SafeRelease(&m_pConvThresholdView);
    SafeRelease(&m_pConvConstants[0]);
    SafeRelease(&m_pConvConstants[1]);
    SafeRelease(&m_pConvPixelShader);
    SafeRelease(&m_pConvVertexShader);
}

HRESULT CDecD3D11::CreateShaderConverter(DXGI_FORMAT sourceFormat, UINT width, UINT height)
{
    if (m_pConvTarget && m_ConvSourceFormat == sourceFormat && m_ConvWidth == width && m_ConvHeight == height)
        return S_OK;

    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;
    ID3D11Device *pDevice = pDeviceContext->device;
    HRESULT hr = S_OK;

    DestroyShaderConverter();

    DbgLog((LOG_TRACE, 10, L"CDecD3D11::CreateShaderConverter(): %ux%u, format %d", width, height, sourceFormat));

    // the shader reads the planes of the surfaces, and writes those of a NV12 texture
    UINT nSupport = 0;
    if (pDevice->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_0 ||
        FAILED(pDevice->CheckFormatSupport(sourceFormat, &nSupport)) ||
        !(nSupport & D3D11_FORMAT_SUPPORT_SHADER_LOAD) ||
        FAILED(pDevice->CheckFormatSupport(DXGI_FORMAT_NV12, &nSupport)) ||
        !(nSupport & D3D11_FORMAT_SUPPORT_RENDER_TARGET))
    {
        DbgLog((LOG_TRACE, 10, L"-> Not supported by the device"));
        return E_FAIL;
    }

    hr = pDevice->CreateVertexShader(g_ConvertShaderVS, sizeof(g_ConvertShaderVS), nullptr, &m_pConvVertexShader);
    if (SUCCEEDED(hr))
        hr = pDevice->CreatePixelShader(g_ConvertShaderPS, sizeof(g_ConvertShaderPS), nullptr, &m_pConvPixelShader);
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Creating the shaders failed with hr: %X", hr));
        goto fail;
    }

    // one set of constants per plane
    for (int i = 0; i < 2 && SUCCEEDED(hr); i++)
    {
        D3D11_BUFFER_DESC bufferDesc{};
        bufferDesc.ByteWidth = sizeof(D3D11ConvertConstants);
        bufferDesc.Usage = D3D11_USAGE_DEFAULT;
        bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr = pDevice->CreateBuffer(&bufferDesc, nullptr, &m_pConvConstants[i]);
    }
    if (FAILED(hr))
    {
        DbgLog((LOG_ERROR, 10, L"-> Creating the constant buffers failed with hr: %X", hr));
        goto fail;
    }

    // dithering thresholds
    {
        D3D11_TEXTURE2D_DESC texDesc{};
        texDesc.Width = CONVERT_THRESHOLD_MAP_SIZE;
        texDesc.Height = CONVERT_THRESHOLD_MAP_SIZE;
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = DXGI_FORMAT_R16_UNORM;
        texDesc.SampleDesc.Count = 1;
        texDesc.Usage = D3D11_USAGE_IMMUTABLE;
        texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA data{};
        data.pSysMem = g_ConvertThresholdMap;
        data.SysMemPitch = CONVERT_THRESHOLD_MAP_SIZE * sizeof(uint16_t);

        ID3D11Texture2D *pThresholds = nullptr;
        hr = pDevice->CreateTexture2D(&texDesc, &data, &pThresholds);
        if (SUCCEEDED(hr))
        {
            hr = pDevice->CreateShaderResourceView(pThresholds, nullptr, &m_pConvThresholdView);
            pThresholds->Release();
        }
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Creating the threshold map failed with hr: %X", hr));
            goto fail;
        }
    }

    // The target is one NV12 texture of the size of the picture, its planes are rendered to one after the other
    {
        D3D11_TEXTURE2D_DESC texDesc{};
        texDesc.Width = width;
        texDesc.Height = height;
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = DXGI_FORMAT_NV12;
        texDesc.SampleDesc.Count = 1;
        texDesc.Usage = D3D11_USAGE_DEFAULT;
        texDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

        hr = pDevice->CreateTexture2D(&texDesc, nullptr, &m_pConvTarget);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Creating the target texture failed with hr: %X", hr));
            goto fail;
        }

        D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
        viewDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        viewDesc.Format = DXGI_FORMAT_R8_UNORM;
        hr = pDevice->CreateRenderTargetView(m_pConvTarget, &viewDesc, &m_pConvTargetViews[0]);
        if (SUCCEEDED(hr))
        {
            viewDesc.Format = DXGI_FORMAT_R8G8_UNORM;
            hr = pDevice->CreateRenderTargetView(m_pConvTarget, &viewDesc, &m_pConvTargetViews[1]);
        }
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Creating the views of the target texture failed with hr: %X", hr));
            goto fail;
        }
    }

    m_ConvSourceFormat = sourceFormat;
    m_ConvWidth = width;
    m_ConvHeight = height;

    return S_OK;

fail:
    DestroyShaderConverter();
    return FAILED(hr) ? hr : E_FAIL;
}

// Views of the two planes of a surface, for the shader. Has to be called with the device context locked.
HRESULT CDecD3D11::GetShaderInputViews(ID3D11Texture2D *pTexture, UINT nSlice, ID3D11ShaderResourceView **ppViews)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;
    HRESULT hr = S_OK;

    D3D11_TEXTURE2D_DESC texDesc{};
    pTexture->GetDesc(&texDesc);

    // Surfaces which were not created for it cannot be read by a shader, their picture is copied to a texture
    // which can. This stays on the GPU.
    if (!(texDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE))
    {
        if (m_pConvCopyTexture == nullptr)
        {
            D3D11_TEXTURE2D_DESC copyDesc{};
            copyDesc.Width = m_ConvWidth;
            copyDesc.Height = m_ConvHeight;
            copyDesc.MipLevels = 1;
            copyDesc.ArraySize = 1;
            copyDesc.Format = texDesc.Format;
            copyDesc.SampleDesc.Count = 1;
            copyDesc.Usage = D3D11_USAGE_DEFAULT;
            copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            hr = pDeviceContext->device->CreateTexture2D(&copyDesc, nullptr, &m_pConvCopyTexture);
            if (FAILED(hr))
            {
                DbgLog((LOG_ERROR, 10, L"-> Creating the shader input texture failed with hr: %X", hr));
                return hr;
            }
        }

        const D3D11_BOX box = {0, 0, 0, m_ConvWidth, m_ConvHeight, 1};
        pDeviceContext->device_context->CopySubresourceRegion(m_pConvCopyTexture, 0, 0, 0, 0, pTexture, nSlice, &box);

        pTexture = m_pConvCopyTexture;
        nSlice = 0;
        texDesc.ArraySize = 1;
    }

    // the views are those of one texture, start over when another one is used
    if (pTexture != m_pConvInputTexture)
    {
        ReleaseShaderInputViews();

        m_pConvInputViews =
            (ID3D11ShaderResourceView **)av_calloc((size_t)texDesc.ArraySize * 2, sizeof(*m_pConvInputViews));
        if (m_pConvInputViews == nullptr)
            return E_OUTOFMEMORY;

        m_nConvInputViews = texDesc.ArraySize * 2;
        m_pConvInputTexture = pTexture;
        m_pConvInputTexture->AddRef();
    }

    if (nSlice * 2 + 1 >= m_nConvInputViews)
        return E_INVALIDARG;

    for (UINT plane = 0; plane < 2; plane++)
    {
        ID3D11ShaderResourceView **ppView = &m_pConvInputViews[nSlice * 2 + plane];
        if (*ppView == nullptr)
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
            viewDesc.Format = plane == 0 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R16G16_UNORM;
            viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            viewDesc.Texture2DArray.MipLevels = 1;
            viewDesc.Texture2DArray.FirstArraySlice = nSlice;
            viewDesc.Texture2DArray.ArraySize = 1;

            hr = pDeviceContext->device->CreateShaderResourceView(pTexture, &viewDesc, ppView);
            if (FAILED(hr))
            {
                DbgLog((LOG_ERROR, 10, L"-> Creating the shader view of slice %u failed with hr: %X", nSlice, hr));
                return hr;
            }
        }
        ppViews[plane] = *ppView;
    }

    return S_OK;
}

// Convert the picture in a surface into m_pConvTarget
HRESULT CDecD3D11::ShaderConvertTexture(ID3D11Texture2D *pTexture, UINT nSlice)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;
    ID3D11DeviceContext *pContext = pDeviceContext->device_context;

    // The output is 8-bit in a 8-bit target. The shader knows nothing about either, it gets them as factors.
    const int nOutputBits = 8;
    const int nTargetBits = 8;

    D3D11ConvertConstants constants[2]{};
    for (int plane = 0; plane < 2; plane++)
    {
        D3D11ConvertConstants &c = constants[plane];
        c.fCodeScale = 65535.0f / (float)(1 << (16 - nOutputBits));
        c.fCodeMax = (float)((1 << nOutputBits) - 1);
        c.fTargetScale = (float)(1 << (nTargetBits - nOutputBits)) / (float)((1 << nTargetBits) - 1);
        c.fDitherAmount = 1.0f;
        c.ThresholdMask[0] = c.ThresholdMask[1] = CONVERT_THRESHOLD_MAP_SIZE - 1;
    }

    // Every component uses another part of the threshold map, so their patterns do not line up. With random
    // dithering the parts are different ones for every frame, which makes the pattern average out over time.
    // With ordered dithering it is the same for every frame.
    constants[1].ThresholdPos0[0] = 19, constants[1].ThresholdPos0[1] = 37;
    constants[1].ThresholdPos1[0] = 43, constants[1].ThresholdPos1[1] = 11;
    if (m_pSettings->GetDitherMode() == LAVDither_Random)
    {
        int32_t *pPositions[3] = {constants[0].ThresholdPos0, constants[1].ThresholdPos0, constants[1].ThresholdPos1};
        for (int i = 0; i < 3; i++)
        {
            // xorshift32
            m_nConvRandom ^= m_nConvRandom << 13;
            m_nConvRandom ^= m_nConvRandom >> 17;
            m_nConvRandom ^= m_nConvRandom << 5;
            pPositions[i][0] += (int32_t)(m_nConvRandom & (CONVERT_THRESHOLD_MAP_SIZE - 1));
            pPositions[i][1] += (int32_t)((m_nConvRandom >> 8) & (CONVERT_THRESHOLD_MAP_SIZE - 1));
        }
    }

    pDeviceContext->lock(pDeviceContext->lock_ctx);

    ID3D11ShaderResourceView *pInputViews[2] = {};
    HRESULT hr = GetShaderInputViews(pTexture, nSlice, pInputViews);
    if (SUCCEEDED(hr))
    {
        pContext->IASetInputLayout(nullptr);
        pContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        pContext->VSSetShader(m_pConvVertexShader, nullptr, 0);
        pContext->HSSetShader(nullptr, nullptr, 0);
        pContext->DSSetShader(nullptr, nullptr, 0);
        pContext->GSSetShader(nullptr, nullptr, 0);
        pContext->PSSetShader(m_pConvPixelShader, nullptr, 0);
        pContext->RSSetState(nullptr);
        pContext->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        pContext->OMSetDepthStencilState(nullptr, 0);

        for (UINT plane = 0; plane < 2; plane++)
        {
            pContext->UpdateSubresource(m_pConvConstants[plane], 0, nullptr, &constants[plane], 0, 0);

            // the chroma plane has half the size
            D3D11_VIEWPORT viewport{};
            viewport.Width = (FLOAT)(m_ConvWidth >> plane);
            viewport.Height = (FLOAT)(m_ConvHeight >> plane);
            viewport.MaxDepth = 1.0f;

            ID3D11ShaderResourceView *pViews[2] = {pInputViews[plane], m_pConvThresholdView};
            pContext->RSSetViewports(1, &viewport);
            pContext->OMSetRenderTargets(1, &m_pConvTargetViews[plane], nullptr);
            pContext->PSSetConstantBuffers(0, 1, &m_pConvConstants[plane]);
            pContext->PSSetShaderResources(0, 2, pViews);
            pContext->Draw(3, 0);
        }

        // leave nothing bound: the target is copied next, and the surface goes back to the decoder
        ID3D11RenderTargetView *pNoTarget = nullptr;
        ID3D11ShaderResourceView *pNoViews[2] = {};
        pContext->OMSetRenderTargets(1, &pNoTarget, nullptr);
        pContext->PSSetShaderResources(0, 2, pNoViews);
    }

    pDeviceContext->unlock(pDeviceContext->lock_ctx);

    return hr;
}

HRESULT CDecD3D11::GetDeintInputView(ID3D11Texture2D *pTexture, UINT nSlice, ID3D11VideoProcessorInputView **ppView)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;

    // the views are those of one texture array, start over when the decoder uses a new one
    if (pTexture != m_pDeintInputTexture)
    {
        if (m_pDeintInputViews)
        {
            for (UINT i = 0; i < m_nDeintInputViews; i++)
                SafeRelease(&m_pDeintInputViews[i]);
            av_freep(&m_pDeintInputViews);
        }
        m_nDeintInputViews = 0;
        SafeRelease(&m_pDeintInputTexture);

        D3D11_TEXTURE2D_DESC texDesc{};
        pTexture->GetDesc(&texDesc);

        m_pDeintInputViews =
            (ID3D11VideoProcessorInputView **)av_calloc(texDesc.ArraySize, sizeof(*m_pDeintInputViews));
        if (m_pDeintInputViews == nullptr)
            return E_OUTOFMEMORY;

        m_nDeintInputViews = texDesc.ArraySize;
        m_pDeintInputTexture = pTexture;
        m_pDeintInputTexture->AddRef();
    }

    if (nSlice >= m_nDeintInputViews)
        return E_INVALIDARG;

    if (m_pDeintInputViews[nSlice] == nullptr)
    {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC viewDesc{};
        viewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        viewDesc.Texture2D.ArraySlice = nSlice;

        HRESULT hr = pDeviceContext->video_device->CreateVideoProcessorInputView(pTexture, m_pDeintEnum, &viewDesc,
                                                                                 &m_pDeintInputViews[nSlice]);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"-> Creating the input view of slice %u failed with hr: %X", nSlice, hr));
            return hr;
        }
    }

    *ppView = m_pDeintInputViews[nSlice];
    return S_OK;
}

// Create the frame of the second field: same properties as the first one, but no buffers
static LAVFrame *d3d11_alloc_field_frame(ILAVVideoCallback *pCallback, const LAVFrame *pFrame)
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

// Deinterlace a hardware frame. On success, the frame is a progressive "direct" frame which is being
// read back, and with frame-per-field output ppSecondField receives the frame of the second field.
// On failure the frame is left untouched.
// Deinterlace the frame and/or convert it to the format which is read back
HRESULT CDecD3D11::ProcessFrame(LAVFrame *pFrame, LAVFrame **ppSecondField)
{
    AVD3D11VADeviceContext *pDeviceContext = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)m_pDevCtx->data)->hwctx;
    AVFrame *src = (AVFrame *)pFrame->priv_data;
    ID3D11Texture2D *pTexture = (ID3D11Texture2D *)src->data[0];
    const UINT nSlice = (UINT)(intptr_t)src->data[1];
    const BOOL bDoubleRate = m_pSettings->GetHWAccelDeintOutput() == DeintOutput_FramePerField;
    const BOOL bDeintFrame = pFrame->interlaced && IsHWDeintEnabled();
    const DXGI_FORMAT outputFormat = GetReadbackFormat();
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

    D3D11_TEXTURE2D_DESC videoTexDesc{};
    pTexture->GetDesc(&videoTexDesc);

    UINT pictureWidth = videoTexDesc.Width, pictureHeight = videoTexDesc.Height;
    if (pFrame->width > 0 && pFrame->height > 0)
    {
        pictureWidth = min(pictureWidth, (UINT)FFALIGN(pFrame->width, 2));
        pictureHeight = min(pictureHeight, (UINT)FFALIGN(pFrame->height, 2));
    }

    // The conversion is done by a pixel shader if the device can do that. The video processor only
    // deinterlaces then, in the format of the surfaces, and is not needed at all for progressive frames.
    const BOOL bConvert = (outputFormat != videoTexDesc.Format);
    BOOL bShader = bConvert && IsShaderConvertEnabled();
    if (bShader && FAILED(CreateShaderConverter(videoTexDesc.Format, pictureWidth, pictureHeight)))
    {
        m_bShaderFailed = TRUE;
        bShader = FALSE;
    }

    const DXGI_FORMAT processorFormat = bShader ? videoTexDesc.Format : outputFormat;
    BOOL bUseProcessor = !bShader || bDeintFrame;

    // A frame converted by the video processor is cropped to the picture, which makes it a plain image of the
    // output format. Otherwise its output is a copy of the surface, with its padding.
    UINT outputWidth = videoTexDesc.Width, outputHeight = videoTexDesc.Height;
    if (processorFormat != videoTexDesc.Format)
    {
        outputWidth = pictureWidth;
        outputHeight = pictureHeight;
    }

    if (bUseProcessor &&
        (m_pDeintProcessor == nullptr || m_DeintTexDesc.Width != videoTexDesc.Width ||
         m_DeintTexDesc.Height != videoTexDesc.Height || m_DeintTexDesc.Format != videoTexDesc.Format ||
         m_DeintOutputFormat != processorFormat || m_DeintOutputWidth != outputWidth ||
         m_DeintOutputHeight != outputHeight || m_bDeintDoubleRate != bDoubleRate))
    {
        hr = CreateDeinterlacer(videoTexDesc, processorFormat, outputWidth, outputHeight, bDoubleRate, rtFrameDuration);
        if (FAILED(hr))
        {
            // Not supported by this device. The conversion is given up first, the next frame tries without it.
            if (processorFormat != videoTexDesc.Format)
            {
                m_bConvertFailed = TRUE;
                return hr;
            }

            // Without deinterlacing the frames are delivered interlaced from now on. The shader still has to
            // convert this one, the format of the output does not change.
            m_bDeintFailed = TRUE;
            if (!bShader)
                return hr;
            bUseProcessor = FALSE;
        }
    }

    // nothing for the video processor to do if it cannot deinterlace this
    if (bShader && bUseProcessor && !m_bDeintAvailable)
        bUseProcessor = FALSE;

    if (!bUseProcessor)
    {
        ReleaseDeintHistory();

        hr = ShaderConvertTexture(pTexture, nSlice);
        if (FAILED(hr))
        {
            // the video processor converts from here on, this frame included
            DbgLog((LOG_ERROR, 10, L"CDecD3D11::ProcessFrame(): Shader conversion failed with hr: %X", hr));
            m_bShaderFailed = TRUE;
            return ProcessFrame(pFrame, ppSecondField);
        }

        hr = ReadbackTextureDirect(pFrame, m_pConvTarget, 0);
        if (FAILED(hr))
        {
            // the frame is read back unconverted instead, which has to match the format reported from now on
            m_bConvertFailed = TRUE;
            return hr;
        }

        av_frame_free(&src);
        return S_OK;
    }

    const BOOL bDeint = bDeintFrame && m_bDeintAvailable;
    if (!bDeint)
        ReleaseDeintHistory();

    LAVFrame *pSecondField = nullptr;
    if (bDeint && bDoubleRate)
        pSecondField = d3d11_alloc_field_frame(m_pCallback, pFrame);

    const int nFields = pSecondField ? 2 : 1;
    for (int field = 0; field < nFields; field++)
    {
        ID3D11VideoProcessorInputView *pInputView = nullptr;
        ID3D11VideoProcessorInputView *pPastViews[D3D11_DEINT_PAST_FRAMES] = {};
        UINT nPastViews = 0;

        pDeviceContext->lock(pDeviceContext->lock_ctx);

        hr = GetDeintInputView(pTexture, nSlice, &pInputView);
        if (SUCCEEDED(hr))
        {
            // reference frames have to be views of the same texture array
            for (UINT i = 0; bDeint && i < m_nDeintPastFrames; i++)
            {
                AVFrame *past = m_pDeintPastFrames[i];
                if (past == nullptr || (ID3D11Texture2D *)past->data[0] != pTexture ||
                    FAILED(GetDeintInputView(pTexture, (UINT)(intptr_t)past->data[1], &pPastViews[nPastViews])))
                    break;
                nPastViews++;
            }

            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.OutputIndex = field;
            stream.InputFrameOrField = m_nDeintFrameCounter * 2 + field;
            stream.PastFrames = nPastViews;
            stream.ppPastSurfaces = nPastViews ? pPastViews : nullptr;
            stream.pInputSurface = pInputView;

            pDeviceContext->video_context->VideoProcessorSetStreamFrameFormat(
                m_pDeintProcessor, 0,
                !bDeint       ? D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE
                : pFrame->tff ? D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST
                              : D3D11_VIDEO_FRAME_FORMAT_INTERLACED_BOTTOM_FIELD_FIRST);
            pDeviceContext->video_context->VideoProcessorSetStreamOutputRate(
                m_pDeintProcessor, 0,
                (bDeint && !bDoubleRate) ? D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_HALF
                                         : D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL,
                FALSE, nullptr);
            hr = pDeviceContext->video_context->VideoProcessorBlt(m_pDeintProcessor, m_pDeintOutputView, 0, 1, &stream);
        }

        pDeviceContext->unlock(pDeviceContext->lock_ctx);

        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"CDecD3D11::ProcessFrame(): Processing failed with hr: %X", hr));
            if (processorFormat != videoTexDesc.Format)
                m_bConvertFailed = TRUE;
            else
                m_bDeintFailed = TRUE;
            break;
        }

        // the deinterlaced picture still has to be converted
        ID3D11Texture2D *pResult = m_pDeintTexture;
        if (bShader)
        {
            hr = ShaderConvertTexture(m_pDeintTexture, 0);
            if (FAILED(hr))
            {
                DbgLog((LOG_ERROR, 10, L"CDecD3D11::ProcessFrame(): Shader conversion failed with hr: %X", hr));
                m_bShaderFailed = TRUE;
                m_bConvertFailed = TRUE;
                break;
            }
            pResult = m_pConvTarget;
        }

        // queue the copy of the result, this happens before the next field or frame is rendered
        hr = ReadbackTextureDirect(field == 0 ? pFrame : pSecondField, pResult, 0);
        if (FAILED(hr))
        {
            // the frame is read back unconverted instead, which has to match the format reported from now on
            if (bConvert)
                m_bConvertFailed = TRUE;
            break;
        }
    }

    if (FAILED(hr))
    {
        // a second field without a picture is dropped
        ReleaseFrame(&pSecondField);

        // nothing was done to the frame if its own field failed
        if (!pFrame->direct)
        {
            // it still has to be converted if only the deinterlacing was given up
            if (bShader && m_bDeintFailed && !m_bConvertFailed)
                return ProcessFrame(pFrame, ppSecondField);
            return hr;
        }
    }

    // the decoded frame is the reference for the next ones
    if (bDeint && m_nDeintPastFrames > 0)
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

    if (!bDeint)
        return S_OK;

    pFrame->interlaced = 0;

    if (pSecondField)
    {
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

    *ppSecondField = pSecondField;
    return S_OK;
}

STDMETHODIMP CDecD3D11::GetPixelFormat(LAVPixelFormat *pPix, int *pBpp, LAVPixelFormat *pPixSoftware)
{
    // Output is always NV12 or P010, the GPU may convert the surfaces before they are read back
    const DXGI_FORMAT format = GetReadbackFormat();

    if (pPix)
        *pPix = m_bReadBackFallback == false ? LAVPixFmt_D3D11 : d3d11va_map_hw_to_lav_format(format);

    if (pBpp)
        *pBpp = (format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_YUY2 || format == DXGI_FORMAT_AYUV)   ? 8
                : (format == DXGI_FORMAT_P010 || format == DXGI_FORMAT_Y210 || format == DXGI_FORMAT_Y410) ? 10
                : (format == DXGI_FORMAT_P016 || format == DXGI_FORMAT_Y216 || format == DXGI_FORMAT_Y416) ? 16
                                                                                                           : 8;

    if (pPixSoftware)
        *pPixSoftware = d3d11va_map_hw_to_lav_format(format);

    return S_OK;
}

STDMETHODIMP_(DWORD) CDecD3D11::GetHWAccelNumDevices()
{
    DWORD nDevices = 0;
    UINT i = 0;
    IDXGIAdapter *pDXGIAdapter = nullptr;
    IDXGIFactory1 *pDXGIFactory = nullptr;

    HRESULT hr = dx.mCreateDXGIFactory1(IID_IDXGIFactory1, (void **)&pDXGIFactory);
    if (FAILED(hr))
        goto fail;

    DXGI_ADAPTER_DESC desc;
    while (SUCCEEDED(pDXGIFactory->EnumAdapters(i, &pDXGIAdapter)))
    {
        pDXGIAdapter->GetDesc(&desc);
        SafeRelease(&pDXGIAdapter);

        // stop when we hit the MS software device
        if (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c)
            break;

        i++;
    }

    nDevices = i;

fail:
    SafeRelease(&pDXGIFactory);
    return nDevices;
}

STDMETHODIMP CDecD3D11::GetHWAccelDeviceInfo(DWORD dwIndex, BSTR *pstrDeviceName, DWORD *dwDeviceIdentifier)
{
    IDXGIAdapter *pDXGIAdapter = nullptr;
    IDXGIFactory1 *pDXGIFactory = nullptr;

    HRESULT hr = dx.mCreateDXGIFactory1(IID_IDXGIFactory1, (void **)&pDXGIFactory);
    if (FAILED(hr))
        goto fail;

    hr = pDXGIFactory->EnumAdapters(dwIndex, &pDXGIAdapter);
    if (FAILED(hr))
        goto fail;

    DXGI_ADAPTER_DESC desc;
    pDXGIAdapter->GetDesc(&desc);

    // stop when we hit the MS software device
    if (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c)
    {
        hr = E_INVALIDARG;
        goto fail;
    }

    if (pstrDeviceName)
        *pstrDeviceName = SysAllocString(desc.Description);

    if (dwDeviceIdentifier)
        *dwDeviceIdentifier = desc.DeviceId;

fail:
    SafeRelease(&pDXGIFactory);
    SafeRelease(&pDXGIAdapter);
    return hr;
}

STDMETHODIMP CDecD3D11::GetHWAccelActiveDevice(BSTR *pstrDeviceName)
{
    CheckPointer(pstrDeviceName, E_POINTER);

    if (m_AdapterDesc.Description[0] == 0)
        return E_UNEXPECTED;

    *pstrDeviceName = SysAllocString(m_AdapterDesc.Description);
    return S_OK;
}
