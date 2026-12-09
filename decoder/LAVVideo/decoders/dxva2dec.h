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
 */

#pragma once
#include "DecBase.h"
#include "avcodec.h"
#include "libavcodec/dxva2.h"

#define DXVA2_MAX_SURFACES 64
#include <memory>

#define DXVA2_QUEUE_SURFACES 4

// Maximum number of previous frames referenced by the hardware deinterlacer
#define DXVA2_DEINT_PAST_FRAMES 2

// Maximum number of surfaces the hardware deinterlacer renders into. Every deinterlaced frame in the
// display queue holds one, the margin covers frames still referenced downstream.
#define DXVA2_DEINT_SURFACES_MAX (DXVA2_QUEUE_SURFACES + 4)
// surfaces which can additionally be out at the filters downstream, with zero-copy output
#define DXVA2_ZEROCOPY_SURFACES 16

typedef HRESULT WINAPI pDirect3DCreate9Ex(UINT, IDirect3D9Ex **);
typedef HRESULT WINAPI pCreateDeviceManager9(UINT *pResetToken, IDirect3DDeviceManager9 **);

typedef struct
{
    int index;
    bool used;
    LPDIRECT3DSURFACE9 d3d;
    uint64_t age;
} d3d_surface_t;

class CDXVA2SurfaceAllocator;

class CDecDXVA2 : public CDecAvcodec
{
  public:
    CDecDXVA2(void);
    virtual ~CDecDXVA2(void);

    // ILAVDecoder
    STDMETHODIMP InitDecoder(AVCodecID codec, const CMediaType *pmt, const MediaSideDataFFMpeg *pSideData);
    STDMETHODIMP GetPixelFormat(LAVPixelFormat *pPix, int *pBpp, LAVPixelFormat *pPixSoftware);
    STDMETHODIMP Flush();
    STDMETHODIMP EndOfStream();

    STDMETHODIMP InitAllocator(IMemAllocator **ppAlloc);
    STDMETHODIMP PostConnect(IPin *pPin);
    STDMETHODIMP_(long) GetBufferCount(long *pMaxBuffers = nullptr);
    STDMETHODIMP_(BOOL) IsInterlaced(BOOL bAllowGuess);
    STDMETHODIMP_(const WCHAR *) GetDecoderName()
    {
        return m_bNative ? L"dxva2n" : (m_bDirect ? L"dxva2cb direct" : L"dxva2cb");
    }
    STDMETHODIMP HasThreadSafeBuffers() { return m_bNative ? S_FALSE : S_OK; }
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

    HRESULT SetNativeMode(BOOL bNative)
    {
        m_bNative = bNative;
        return S_OK;
    }

  protected:
    HRESULT AdditionaDecoderInit();
    HRESULT PostDecode();
    HRESULT HandleDXVA2Frame(LAVFrame *pFrame);
    HRESULT DeliverDXVA2Frame(LAVFrame *pFrame);
    BOOL IsHardwareAccelerator() { return TRUE; }

    bool CopyFrame(LAVFrame *pFrame);
    bool DeliverDirect(LAVFrame *pFrame);

    // Hardware deinterlacing for the copy-back path
    BOOL IsHWDeintEnabled();
    HRESULT CreateDeinterlacer(const D3DSURFACE_DESC &surfaceDesc, BOOL bDoubleRate, REFERENCE_TIME rtFrameDuration);
    void DestroyDeinterlacer();
    void ReleaseDeintHistory();
    HRESULT DeinterlaceFrame(LAVFrame *pFrame, LAVFrame **ppSecondField);

    // Conversion to 8-bit on the GPU for the copy-back path
    BOOL IsHWConvertEnabled();
    HRESULT CreateConverter(const D3DSURFACE_DESC &surfaceDesc, UINT outputWidth, UINT outputHeight,
                            REFERENCE_TIME rtFrameDuration);
    void DestroyConverter();
    HRESULT ConvertFrame(LAVFrame *pFrame);
    void SetFramePixelFormat(LAVFrame *pFrame);

    // Read-ahead of the queued frames in the copy-back path
    void StartReadAhead(LAVFrame *pFrame);
    void StopReadAhead();
    HRESULT QueueDXVA2Frame(LAVFrame *pFrame);

  private:
    HRESULT InitD3D(UINT lAdapter);
    HRESULT InitD3DEx(UINT lAdapter);
    HRESULT InitD3DAdapterIdentifier(UINT lAdapter);
    STDMETHODIMP DestroyDecoder(bool bFull, bool bNoAVCodec = false);
    STDMETHODIMP FreeD3DResources();
    STDMETHODIMP LoadDXVA2Functions();

    HRESULT CreateD3DDeviceManager(IDirect3DDevice9 *pDevice, UINT *pReset, IDirect3DDeviceManager9 **ppManager);
    HRESULT CreateDXVAVideoService(IDirect3DDeviceManager9 *pManager, IDirectXVideoDecoderService **ppService);
    HRESULT FindVideoServiceConversion(AVCodecID codec, int profile, int level, D3DFORMAT suggestedOutput, GUID *input,
                                       D3DFORMAT *output);
    HRESULT FindDecoderConfiguration(const GUID &input, const DXVA2_VideoDesc *pDesc,
                                     DXVA2_ConfigPictureDecode *pConfig);

    HRESULT CreateDXVA2Decoder(int nSurfaces = 0, IDirect3DSurface9 **ppSurfaces = nullptr);
    HRESULT SetD3DDeviceManager(IDirect3DDeviceManager9 *pDevManager);
    HRESULT DXVA2NotifyEVR();
    HRESULT RetrieveVendorId(IDirect3DDeviceManager9 *pDevManager);
    HRESULT CheckHWCompatConditions(GUID decoderGuid);
    HRESULT FillHWContext(dxva_context *ctx);

    HRESULT ReInitDXVA2Decoder(AVCodecContext *c);

    static enum AVPixelFormat get_dxva2_format(struct AVCodecContext *s, const enum AVPixelFormat *pix_fmts);
    static int get_dxva2_buffer(struct AVCodecContext *c, AVFrame *pic, int flags);
    static void free_dxva2_buffer(void *opaque, uint8_t *data);

    STDMETHODIMP FlushDisplayQueue(BOOL bDeliver);
    STDMETHODIMP FlushFromAllocator();

  private:
    friend class CDXVA2SurfaceAllocator;
    BOOL m_bNative = FALSE;
    BOOL m_bDirect = FALSE;
    CDXVA2SurfaceAllocator *m_pDXVA2Allocator = nullptr;

    struct
    {
        HMODULE d3dlib;
        pDirect3DCreate9Ex *direct3DCreate9Ex;

        HMODULE dxva2lib;
        pCreateDeviceManager9 *createDeviceManager;
    } dx;

    IDirect3D9 *m_pD3D = nullptr;
    IDirect3DDevice9 *m_pD3DDev = nullptr;
    IDirect3DDeviceManager9 *m_pD3DDevMngr = nullptr;
    UINT m_pD3DResetToken = 0;
    HANDLE m_hDevice = INVALID_HANDLE_VALUE;

    IDirectXVideoDecoderService *m_pDXVADecoderService = nullptr;
    IDirectXVideoDecoder *m_pDecoder = nullptr;
    DXVA2_ConfigPictureDecode m_DXVAVideoDecoderConfig;

    int m_NumSurfaces = 0;
    d3d_surface_t m_pSurfaces[DXVA2_MAX_SURFACES];
    uint64_t m_CurrentSurfaceAge = 1;

    LPDIRECT3DSURFACE9 m_pRawSurface[DXVA2_MAX_SURFACES];

    BOOL m_bFailHWDecode = FALSE;

    // Video processor used for hardware deinterlacing in the copy-back path
    IDirectXVideoProcessorService *m_pDeintService = nullptr;
    // one processor per field order: [0] top field first, [1] bottom field first
    IDirectXVideoProcessor *m_pDeintProcessor[2] = {};
    AVBufferPool *m_pDeintSurfacePool = nullptr;
    DXVA2_VideoDesc m_DeintVideoDesc{};
    DXVA2_ProcAmpValues m_DeintProcAmp{};

    // previous frames, most recent first, used as reference by the deinterlacer
    AVFrame *m_pDeintPastFrames[DXVA2_DEINT_PAST_FRAMES] = {};
    UINT m_nDeintPastFrames = 0;

    BOOL m_bDeintDoubleRate = FALSE;
    BOOL m_bDeintFailed = FALSE;
    REFERENCE_TIME m_rtDeintFrameDuration = 0;
    LONGLONG m_nDeintFrameCounter = 0;

    IDirectXVideoProcessorService *m_pConvertService = nullptr;
    IDirectXVideoProcessor *m_pConvertProcessor = nullptr;
    AVBufferPool *m_pConvertSurfacePool = nullptr;
    DXVA2_VideoDesc m_ConvertVideoDesc{};
    DXVA2_ProcAmpValues m_ConvertProcAmp{};
    BOOL m_bConvertFailed = FALSE;
    UINT m_ConvertOutputWidth = 0;
    UINT m_ConvertOutputHeight = 0;

    std::shared_ptr<class CDXVA2SurfaceLocker> m_pSurfaceLocker;

    LAVFrame *m_FrameQueue[DXVA2_QUEUE_SURFACES];
    int m_FrameQueuePosition = 0;

    AVPixelFormat m_DecoderPixelFormat = AV_PIX_FMT_NONE;
    DWORD m_dwSurfaceWidth = 0;
    DWORD m_dwSurfaceHeight = 0;
    D3DFORMAT m_eSurfaceFormat = D3DFMT_UNKNOWN;
    DWORD m_dwVendorId = 0;
    DWORD m_dwDeviceId = 0;
    char m_cDeviceName[512] = {0};
    GUID m_guidDecoderDevice = GUID_NULL;
    int m_DisplayDelay = DXVA2_QUEUE_SURFACES;

    CMediaType m_MediaType;
};
