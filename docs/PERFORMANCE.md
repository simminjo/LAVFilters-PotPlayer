# Measurements

These are the numbers recorded while the changes of this fork were developed. They are from one machine and
a small set of files, and they are here to show what each change did there, not to promise the same elsewhere.

## Test system

| | |
|---|---|
| GPU | NVIDIA GeForce GTX 1650 |
| CPU | AMD A10-6700 (2 cores / 4 threads, SSE4.1 and AVX, no AVX2) |
| OS | Windows 11, 64-bit |
| Player | PotPlayer 64-bit (its built-in video transform takes 8-bit NV12 from the decoder, also for 10/12-bit video) |
| Build | LAV Filters 0.83 with the changes of this fork, x64 |

## Test content

| Name used below | Format |
|---|---|
| 4K60 12-bit | 3840x2160, 60 fps, HEVC Main 12 (4:2:0, 12-bit), progressive, MKV |
| 1080i 8-bit | 1920x1080, interlaced (25 frames / 50 fields per second), MPEG-2, 8-bit, MPEG-TS |
| 1080p60 8-bit | 1920x1080, 60 fps, progressive, MPEG-TS |

## How it was measured

- **PotPlayer CPU usage**: processor time of the player process over 4 second windows during playback, as a
  share of all 4 logical processors. GPU numbers are the per-engine utilization of the same process.
- **Bench, maximum speed**: a small DirectShow graph (file source, LAV Splitter, LAV Video, a sink which only
  accepts what PotPlayer accepts) running without a clock. Frames per second, and processor time per frame.
- **Bench, real time**: the same graph with a clock, or with EVR as the renderer. Processor time per frame.

Runs were repeated, the ranges below are what the repeats gave. Small differences are within the noise of this
machine.

## Against LAV Filters 0.83

The official 0.83 build and this fork, same file and same graph, bench at maximum speed with 16-bit output.
These are from before the options further down existed, so they show the change to D3D11 copy-back alone
(starting the copy from the GPU when a frame is queued instead of when it is delivered).

| Content | | Maximum speed | CPU per frame |
|---|---|---|---|
| 4K60 12-bit, D3D11 copy-back | LAV Filters 0.83 | 51.3 fps | 19.5 ms |
| | this fork | 80.8 fps (+57%) | 12.6 ms |
| A lower resolution HEVC file, D3D11 copy-back | LAV Filters 0.83 | 215 fps | 4.9 ms |
| | this fork | 275 fps | 3.8 ms |

The official build stays below the 60 frames per second of the file, so it cannot play it in real time on this
system even when the GPU decodes.

What started the work was worse than that: with D3D11 selected as the hardware decoder, the playback
information of PotPlayer showed less than 20 frames per second for this file, and that hardware decoding was
not in use, the file was being decoded in software. This was read from the player before any of the changes
(with LAV Filters 0.81); it was not recorded with the bench used for the tables here, and why the decoder fell
back to software at that time was not investigated. After the changes the same file plays at 60 frames per
second without dropped frames (tables below).

For one 4K 16-bit frame (24.9 MB) the wait for the download from the GPU was 4.7 ms when it was requested at
delivery, and 0.07 ms once the copy had been queued ahead. The copy into the buffer of the next filter took
5.7 ms, which is what the later changes went after.

CUVID, which the test system used before, decoded the same file at 46.7 fps.

Copying the frame with more than one thread was tried and removed: it did not get faster on this CPU (76 - 80
fps) and cost much more processor time (21 ms per frame with 2 threads, 34 ms with 4).

HEVC 4:2:0 12-bit with DXVA2: LAV Filters 0.83 decodes it in software, with this fork (and the FFmpeg patch)
the GPU decodes it. DXVA2 copy-back reached 58 - 59 fps with this file before the changes below.

### Real time playback, 4K60 12-bit, EVR as the renderer

| Decoder | Playback rate | Displayed | Dropped |
|---|---|---|---|
| D3D11 copy-back | 1x, 2 minutes | 60.0 fps (59 - 61) | 0 of 7199 |
| DXVA2 native | 1x, 2 minutes | 60.0 fps (59 - 61) | 0 of 7200 |
| D3D11 copy-back | 1.5x / 2x | 90.0 / 120.0 fps | 0 |
| DXVA2 native | 1.5x / 2x | 90.0 / 120.0 fps | 0 |
| DXVA2 copy-back | 1x | 60 fps | 0 of 900 |

### For reference: native mode in PotPlayer

Copy-back is what these changes are about, but native mode is lighter where it can be used. Measured in
PotPlayer with its built-in video transform turned off, in an earlier run than the table below (copy-back was
at 16.5% in that run):

| | CPU usage of the player |
|---|---|
| DXVA2 native, 4K60 12-bit | 5.7% |
| D3D11 copy-back, same run | 16.5% |
| Software decoding (what happened before DXVA2 could decode 12-bit) | about 48%, not real time |

### D3D11 native mode in PotPlayer (the "PotPlayer: D3D11 native, no video processing" option)

How PotPlayer connects LAV Video was recorded with a build which logs the connection. PotPlayer 64-bit with
its Direct3D 11 renderer, D3D11 as the hardware decoder, hardware device on automatic:

| Filter of PotPlayer | What it accepted from LAV Video |
|---|---|
| "Built-in Video Codec/Transform" | NV12. P010 and P016 were refused, on its video pin and its two subtitle pins. It does not support D3D11 native mode. |
| "Built-in Direct3D11 Video Renderer" | NV12 and P010, in D3D11 native mode. P016 was refused. |

PotPlayer tries the transform filter first. LAV Video offers P010 or P016 before NV12 for 10/12-bit video, the
transform filter refuses those and takes NV12, and the decoder is in copy-back mode with 8-bit output. This is
what all the other tables of this document measure. If the transform filter gets no connection at all,
PotPlayer connects LAV Video to the renderer, and that is what the option makes use of.

With the option on, connection as recorded:

| Content | Connected to | Format | Mode |
|---|---|---|---|
| 3840x2160, 60 fps, HEVC Main 10 | Direct3D 11 renderer | P010 | D3D11 native |
| 4K60 12-bit (HEVC Main 12) | Direct3D 11 renderer | P010 | D3D11 native |
| 3840x2160, 30 fps, H.264, 8-bit | Direct3D 11 renderer | NV12 | D3D11 native |

The picture was correct with all three. The video processing of PotPlayer was not applied, as expected: it is
done by the transform filter. The CPU and GPU usage in this mode was not measured yet.

Two things had to be fixed for this to work:

- 12-bit HEVC: the GPU of the test system decodes it into P010 surfaces, and the renderer takes P010 but not
  P016. LAV Video expected P016 surfaces at that point and gave up native mode because the connection was
  P010. It now checks which format the surfaces are going to have.
- Zero-copy output with the Direct3D 11 renderer of PotPlayer connected directly, in copy-back mode: the
  renderer showed earlier frames in between, it does not read samples which are not from its own allocator.
  Zero-copy output is not used with this renderer anymore.

## PotPlayer, 4K60 12-bit, D3D11 copy-back

| Configuration | CPU usage of the player |
|---|---|
| Fork with all new options off (CPU conversion to 8-bit, copy into the player's buffer) | 20.6% |
| + GPU conversion to 8-bit, + prefetching in the copy | 17.2 - 18.9% |
| + zero-copy output | 14.6 - 15.2% |
| Same, with the conversion done by the pixel shader | 12.3 - 16.2% (average 13.8%) |

GPU video decoding stayed at 23 - 25% in all of them, which is what real time decoding of this file takes.
The pixel shader raised the 3D engine utilization of the player from about 31% to about 33%.

## Per change, bench

### Conversion of 10/12-bit to 8-bit on the GPU (4K60 12-bit, 8-bit NV12 output)

| Decoder | | Maximum speed | Real time, CPU per frame |
|---|---|---|---|
| D3D11 copy-back | conversion on the CPU | 99 - 104 fps | 8.5 ms |
| D3D11 copy-back | conversion on the GPU | 135 - 144 fps | 5.8 ms |
| DXVA2 copy-back | conversion on the CPU | 67 - 71 fps | 7.9 ms |
| DXVA2 copy-back | conversion on the GPU | 82 - 90 fps | 4.4 ms |

Only half as much data is read back from the GPU, and the CPU does not convert anything.

### Read-ahead for DXVA2 copy-back (4K60 12-bit)

Locking a Direct3D 9 surface downloads it from the GPU every time, which took 5 - 6 ms for a 4K P010 surface
here. A worker locks the surfaces of queued frames ahead of time.

| | Before | After |
|---|---|---|
| Maximum speed, conversion on the CPU | 72 fps | 84 fps |
| Maximum speed, conversion on the GPU | 92 fps | 108 fps |

The output is bit-identical, and the processor time in real time playback did not change.

### Prefetching in the copy loops (4K60 12-bit, conversion on the CPU)

The copy out of read-back memory ran at 4.4 GB/s with the streaming SSE loop on this CPU, and at up to
7.6 GB/s with a software prefetch 1024 bytes ahead. A 256-bit AVX version was slower (4.1 GB/s) and was not
added. The prefetch is only used on CPUs without AVX2; newer ones were not tested and are left alone.

| Decoder | | Maximum speed | Real time, CPU per frame |
|---|---|---|---|
| D3D11 copy-back | without | 91 - 95 fps | 10.1 - 10.4 ms |
| D3D11 copy-back | with | 108 - 112 fps | 8.6 - 9.0 ms |
| DXVA2 copy-back | without | 66 - 67 fps | 8.8 - 9.4 ms |
| DXVA2 copy-back | with | 74 fps | 6.9 ms |

### Zero-copy output

| Content, decoder | | Maximum speed | CPU per frame |
|---|---|---|---|
| 4K60 12-bit, GPU conversion, D3D11 copy-back | copied | 148 - 155 fps | 6.2 - 6.7 ms |
| | zero-copy | 225 - 237 fps | 4.1 - 4.3 ms |
| 4K60 12-bit, GPU conversion, DXVA2 copy-back | copied | 103 - 110 fps | 5.2 - 5.7 ms |
| | zero-copy | 125 - 140 fps | 2.6 - 3.8 ms |
| 4K60 12-bit, 16-bit output, D3D11 copy-back | copied | 82 fps | 11.7 ms |
| | zero-copy | 174 fps | 6.0 ms |
| 1080i 8-bit, D3D11 copy-back | copied | 386 fps | 2.6 ms |
| | zero-copy | 386 fps | 2.4 ms |

The sink of the bench does not read the frames, which is the best case. What is gained in a player depends on
what the next filter does with the buffer: in PotPlayer it was about 3 percentage points of CPU usage (table
at the top). With EVR connected directly, the processor time per frame went slightly up instead (5.3 - 6.1 ms
to 6.3 - 6.8 ms), because EVR has to copy the frame into its own surface either way and does that slower.

### Pixel shader conversion (4K60 12-bit, D3D11 copy-back, zero-copy output)

| | Maximum speed | Real time with EVR, CPU per frame |
|---|---|---|
| Video processor of the driver | 216 - 240 fps | 7.4 ms |
| Pixel shader, reading the decoder surfaces | 210 - 220 fps | 6.8 ms |
| Pixel shader, with a copy on the GPU first | 186 - 203 fps | |

The shader was added for its output, not for speed. Error against the 12-bit source, in steps of the 8-bit
output, one frame of the 4K60 12-bit file (79% of its samples do not fit into 8 bits exactly):

| Conversion | Mean error | RMS error | Largest error of a 16x16 block average |
|---|---|---|---|
| CPU, random dithering | +0.0001 | 0.371 | 0.120 |
| GPU, video processor of the driver | -0.6391 | 0.734 | 1.166 |
| GPU, pixel shader, ordered dithering | +0.0001 | 0.371 | 0.075 |
| GPU, pixel shader, random dithering | 0.0000 | 0.371 | 0.071 |

The video processor rescales the range of the values, which makes the picture darker by more than half a
step, and it does not dither. The output of the shader was compared with `floor(value / 256 + threshold)`
computed from the 16-bit output of the same frames: all 12.4 million samples of each of 4 frames were equal.

### Hardware deinterlacing in copy-back mode

| Content, decoder | Result |
|---|---|
| 1080i 8-bit, D3D11 copy-back, in PotPlayer | 25 interlaced frames per second delivered as 50 progressive frames |
| 1080i 8-bit, DXVA2 copy-back, real time with EVR | 50 fps, no dropped frames, 3% CPU usage |

The output was checked against the source: with one frame per field, the lines of the field in every output
frame are bit-identical to the source field (no change of levels or colors), top field first, then bottom.

Processor time per output frame, 1080i 8-bit, D3D11 copy-back:

| Deinterlacing | Output | CPU per output frame | Maximum speed |
|---|---|---|---|
| None | 25i | 2.3 - 2.6 ms | |
| Hardware (this fork) | 50p | 2.1 - 2.3 ms | above 264 fps |
| Hardware (this fork) | 25p | 2.5 ms | |
| Software, YADIF | 50p | 9.6 - 10.6 ms | 139 fps |
| Software, YADIF | 25p | 16.2 ms | |
| Software, BWDIF | 50p | 8.1 - 8.7 ms | 162 fps |
| CUVID with its hardware deinterlacing | 50p | 1.7 ms | above 264 fps |

On this GPU the video processor does not deinterlace 10-bit surfaces. Such streams are delivered as they are.

## What was checked for correctness

- Zero-copy output against copied output, frame hashes: equal for 4K60 12-bit (8-bit and 16-bit output) and
  1080i 8-bit, with and without deinterlacing, D3D11 and DXVA2 copy-back.
- Samples kept by the sink across seeks and released after the graph was torn down: passed with 3 and 8
  samples kept, D3D11 and DXVA2 copy-back. 480 seeks in a row without a failure.
- With the new options off, the output of every build was compared with the one before it.
- The 32-bit build against the 64-bit build, frame hashes: equal with hardware decoding in every combination
  tried (4K60 12-bit with D3D11 and DXVA2 copy-back, 8-bit and 16-bit output, GPU conversion and zero-copy
  output; 1080i with hardware deinterlacing). 40 seeks with samples kept by the sink passed in each of these.
  With software decoding of MPEG-2, 2 - 3 of 3.1 million samples of a frame differed by one step between the
  32-bit and the 64-bit build of FFmpeg.

- With the "PotPlayer: D3D11 native" option off and on, the output of the 64-bit and of the 32-bit build
  against the released 0.83-1 build, frame hashes in the bench: equal in 7 configurations each (4K60 12-bit
  with GPU conversion and zero-copy output, with conversion on the CPU, with 16-bit zero-copy output; 4K60
  10-bit with GPU conversion and with 10-bit output; 4K 8-bit H.264; DXVA2 copy-back with GPU conversion).
  The sink of the bench is not a filter of PotPlayer, so this shows that nothing else changed, not that the
  option works; that was checked in PotPlayer, see above.

- Filters downstream holding on to many samples (zero-copy output with GPU conversion, the sink keeping 12 and
  all 26 samples of its allocator): the output stays the same as without. Before, the conversion on the GPU
  was given up for the rest of the stream once the pool of the decoder ran out, which changed 18 of 26 frames
  with D3D11 and 2 of 26 with DXVA2 copy-back.
- After the changes of LAV Filters made since 0.83 were merged: software decoding of H.264 and MPEG-2, with and
  without YADIF, against the released 0.83-1 build: equal.

## What was not tested

- GPUs of other vendors, and other NVIDIA generations.
- Video with a width which is not a multiple of 16, for which the buffers read back can have a pitch the fast
  copy functions cannot work with. Such buffers are copied first now; no such file was at hand to run this.
- What LAV Filters added after 0.83 (10-bit 4:2:2 software deinterlacing, v210 and rawvideo field order,
  HLS/DASH): only that nothing else changed was checked.
- The "PotPlayer: D3D11 native" option: CPU and GPU usage, seeking and switching files many times, interlaced
  video (the renderer deinterlaces in native mode, not the decoder), renderers of PotPlayer other than its
  Direct3D 11 renderer, and other versions of PotPlayer than the one on the test system.
- The 32-bit build in a player: it was only run in the bench.
- Players other than PotPlayer, apart from EVR in the bench.
- CPUs with AVX2.
