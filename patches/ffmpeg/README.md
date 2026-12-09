# FFmpeg patches

The `ffmpeg` submodule points at the unmodified LAV Filters FFmpeg tree. The patches in this folder have to be
applied to it before FFmpeg is built:

    cd ffmpeg
    git apply ../patches/ffmpeg/0001-hevc-offer-DXVA2-for-4-2-0-12-bit.patch

| Patch | What it does |
|---|---|
| `0001-hevc-offer-DXVA2-for-4-2-0-12-bit.patch` | Lets the HEVC decoder offer DXVA2 for 4:2:0 12-bit streams. DXVA2 has no picture parameters for the range extensions, but the NVIDIA Main12 decoder accepts the Main/Main10 ones. LAV Video only uses this on NVIDIA GPUs. Without the patch, DXVA2 (copy-back and native) falls back to software decoding for such streams; D3D11 is not affected. |
