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

#pragma once
#include "DecBase.h"
#include "avcodec.h"

#include <d3d11.h>
#include <dxgi.h>

#include "d3d11/D3D11SurfaceAllocator.h"

extern "C"
{
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_d3d11va.h"
#include "libavcodec/d3d11va.h"
#include "libavcodec/h265_rext_profiles.h"
}

#define D3D11_QUEUE_SURFACES 4

// Maximum number of staging textures used by the direct copy-back path. Every frame in the
// display queue holds one, plus the frame currently being copied out downstream; the margin
// covers frames still referenced downstream. Textures are only created on demand.
#define D3D11_STAGING_POOL_MAX (D3D11_QUEUE_SURFACES + 4)

// Maximum number of previous frames referenced by the hardware deinterlacer
#define D3D11_DEINT_PAST_FRAMES 2

typedef HRESULT(WINAPI *PFN_CREATE_DXGI_FACTORY1)(REFIID riid, void **ppFactory);

class CDecD3D11 : public CDecAvcodec
{
  public:
    CDecD3D11(void);
    virtual ~CDecD3D11(void);

    // ILAVDecoder
    STDMETHODIMP Check();
    STDMETHODIMP InitDecoder(AVCodecID codec, const CMediaType *pmt, const MediaSideDataFFMpeg *pSideData);
    STDMETHODIMP GetPixelFormat(LAVPixelFormat *pPix, int *pBpp, LAVPixelFormat *pPixSoftware);
    STDMETHODIMP Flush();
    STDMETHODIMP EndOfStream();

    STDMETHODIMP InitAllocator(IMemAllocator **ppAlloc);
    STDMETHODIMP PostConnect(IPin *pPin);
    STDMETHODIMP BreakConnect();
    STDMETHODIMP_(long) GetBufferCount(long *pMaxBuffers = nullptr);
    STDMETHODIMP_(BOOL) IsInterlaced(BOOL bAllowGuess);
    STDMETHODIMP_(const WCHAR *) GetDecoderName()
    {
        return m_bReadBackFallback ? (m_bDirect ? L"d3d11 cb direct" : L"d3d11 cb") : L"d3d11 native";
    }
    STDMETHODIMP HasThreadSafeBuffers() { return S_FALSE; }
    STDMETHODIMP SetDirectOutput(BOOL bDirect)
    {
        m_bDirect = bDirect;
        return S_OK;
    }
    STDMETHODIMP_(DWORD) GetHWAccelNumDevices();
    STDMETHODIMP GetHWAccelDeviceInfo(DWORD dwIndex, BSTR *pstrDeviceName, DWORD *dwDeviceIdentifier);
    STDMETHODIMP GetHWAccelActiveDevice(BSTR *pstrDeviceName);

    // CDecBase
    STDMETHODIMP Init();

  protected:
    HRESULT AdditionaDecoderInit();
    HRESULT PostDecode();

    HRESULT HandleDXVA2Frame(LAVFrame *pFrame);
    HRESULT DeliverD3D11Frame(LAVFrame *pFrame);
    HRESULT DeliverD3D11Readback(LAVFrame *pFrame);
    HRESULT DeliverD3D11ReadbackDirect(LAVFrame *pFrame);
    HRESULT StartD3D11ReadbackDirect(LAVFrame *pFrame);
    HRESULT ReadbackTextureDirect(LAVFrame *pFrame, ID3D11Texture2D *pTexture, UINT nSubresource);
    HRESULT QueueD3D11Frame(LAVFrame *pFrame);
    HRESULT AcquireStagingTexture(const D3D11_TEXTURE2D_DESC &videoTexDesc, AVBufferRef **ppBuffer);
    void ReleaseStagingPool();

    // Hardware deinterlacing for the copy-back path
    BOOL IsHWDeintEnabled();
    BOOL IsHWConvertEnabled();
    DXGI_FORMAT GetReadbackFormat();
    HRESULT CreateDeinterlacer(const D3D11_TEXTURE2D_DESC &videoTexDesc, DXGI_FORMAT outputFormat, UINT outputWidth,
                               UINT outputHeight, BOOL bDoubleRate, REFERENCE_TIME rtFrameDuration);
    void DestroyDeinterlacer();
    void ReleaseDeintHistory();
    HRESULT GetDeintInputView(ID3D11Texture2D *pTexture, UINT nSlice, ID3D11VideoProcessorInputView **ppView);
    HRESULT ProcessFrame(LAVFrame *pFrame, LAVFrame **ppSecondField);

    // Conversion to 8-bit with a pixel shader, for the copy-back path
    BOOL IsShaderConvertEnabled();
    HRESULT CreateShaderConverter(DXGI_FORMAT sourceFormat, UINT width, UINT height);
    void DestroyShaderConverter();
    void ReleaseShaderInputViews();
    HRESULT GetShaderInputViews(ID3D11Texture2D *pTexture, UINT nSlice, ID3D11ShaderResourceView **ppViews);
    HRESULT ShaderConvertTexture(ID3D11Texture2D *pTexture, UINT nSlice);

    BOOL IsHardwareAccelerator() { return TRUE; }

  private:
    STDMETHODIMP DestroyDecoder(bool bFull);

    STDMETHODIMP ReInitD3D11Decoder(AVCodecContext *c);

    STDMETHODIMP CreateD3D11Device(UINT nDeviceIndex, ID3D11Device **ppDevice, DXGI_ADAPTER_DESC *pDesc);
    STDMETHODIMP CreateD3D11Decoder();
    STDMETHODIMP AllocateFramesContext(int width, int height, DXGI_FORMAT format, int nSurfaces,
                                       AVBufferRef **pFramesCtx);

    STDMETHODIMP FindVideoServiceConversion(AVCodecID codec, int profile, int level, DXGI_FORMAT &surface_format, GUID *input);
    STDMETHODIMP FindDecoderConfiguration(const D3D11_VIDEO_DECODER_DESC *desc, D3D11_VIDEO_DECODER_CONFIG *pConfig);

    STDMETHODIMP FillHWContext(AVD3D11VAContext *ctx);

    STDMETHODIMP FlushDisplayQueue(BOOL bDeliver);

    static enum AVPixelFormat get_d3d11_format(struct AVCodecContext *s, const enum AVPixelFormat *pix_fmts);
    static int get_d3d11_buffer(struct AVCodecContext *c, AVFrame *pic, int flags);

  private:
    CD3D11SurfaceAllocator *m_pAllocator = nullptr;

    AVBufferRef *m_pDevCtx = nullptr;
    AVBufferRef *m_pFramesCtx = nullptr;

    D3D11_VIDEO_DECODER_CONFIG m_DecoderConfig;
    ID3D11VideoDecoder *m_pDecoder = nullptr;

    int m_nOutputViews = 0;
    ID3D11VideoDecoderOutputView **m_pOutputViews = nullptr;

    DWORD m_dwSurfaceWidth = 0;
    DWORD m_dwSurfaceHeight = 0;
    DWORD m_dwSurfaceCount = 0;
    DXGI_FORMAT m_SurfaceFormat = DXGI_FORMAT_UNKNOWN;

    BOOL m_bReadBackFallback = FALSE;
    BOOL m_bDirect = FALSE;
    BOOL m_bFailHWDecode = FALSE;

    BOOL m_bP016ToP010Fallback = FALSE;

    // CPU-readable staging textures for the direct copy-back path, and the format they were created for
    AVBufferPool *m_pStagingPool = nullptr;
    D3D11_TEXTURE2D_DESC m_StagingTexDesc{};

    // Video processor used for hardware deinterlacing in the copy-back path
    ID3D11VideoProcessorEnumerator *m_pDeintEnum = nullptr;
    ID3D11VideoProcessor *m_pDeintProcessor = nullptr;
    ID3D11Texture2D *m_pDeintTexture = nullptr;
    ID3D11VideoProcessorOutputView *m_pDeintOutputView = nullptr;
    D3D11_TEXTURE2D_DESC m_DeintTexDesc{};

    // input views of the decoder texture array, one per slice, created on demand
    ID3D11Texture2D *m_pDeintInputTexture = nullptr;
    ID3D11VideoProcessorInputView **m_pDeintInputViews = nullptr;
    UINT m_nDeintInputViews = 0;

    // previous frames, most recent first, used as reference by the deinterlacer
    AVFrame *m_pDeintPastFrames[D3D11_DEINT_PAST_FRAMES] = {};
    UINT m_nDeintPastFrames = 0;

    BOOL m_bDeintDoubleRate = FALSE;
    BOOL m_bDeintFailed = FALSE;
    BOOL m_bDeintAvailable = FALSE;
    BOOL m_bConvertFailed = FALSE;
    DXGI_FORMAT m_DeintOutputFormat = DXGI_FORMAT_UNKNOWN;
    UINT m_DeintOutputWidth = 0;
    UINT m_DeintOutputHeight = 0;
    UINT m_nDeintFrameCounter = 0;

    // Pixel shader used to convert to 8-bit in the copy-back path
    ID3D11VertexShader *m_pConvVertexShader = nullptr;
    ID3D11PixelShader *m_pConvPixelShader = nullptr;
    ID3D11Buffer *m_pConvConstants[2] = {};
    ID3D11ShaderResourceView *m_pConvThresholdView = nullptr;
    ID3D11Texture2D *m_pConvTarget = nullptr;
    ID3D11RenderTargetView *m_pConvTargetViews[2] = {};
    DXGI_FORMAT m_ConvSourceFormat = DXGI_FORMAT_UNKNOWN;
    UINT m_ConvWidth = 0;
    UINT m_ConvHeight = 0;

    // views of the planes of the texture the shader reads, two per slice, created on demand
    ID3D11Texture2D *m_pConvInputTexture = nullptr;
    ID3D11ShaderResourceView **m_pConvInputViews = nullptr;
    UINT m_nConvInputViews = 0;

    // stands in for surfaces which a shader cannot read
    ID3D11Texture2D *m_pConvCopyTexture = nullptr;

    BOOL m_bShaderFailed = FALSE;
    uint32_t m_nConvRandom = 0x9e3779b9;

    LAVFrame *m_FrameQueue[D3D11_QUEUE_SURFACES];
    int m_FrameQueuePosition = 0;
    int m_DisplayDelay = D3D11_QUEUE_SURFACES;

    struct
    {
        HMODULE d3d11lib;
        PFN_D3D11_CREATE_DEVICE mD3D11CreateDevice;

        HMODULE dxgilib;
        PFN_CREATE_DXGI_FACTORY1 mCreateDXGIFactory1;
    } dx = {0};

    DXGI_ADAPTER_DESC m_AdapterDesc = {0};

    friend class CD3D11SurfaceAllocator;
};
