LAV Filters - PotPlayer fork
=============================

**[Download the setup (latest release)](https://github.com/simminjo/LAVFilters-PotPlayer/releases/latest)** · **[설치 파일 받기 (최신 릴리스)](https://github.com/simminjo/LAVFilters-PotPlayer/releases/latest)**

[한국어 설명은 아래에 있습니다.](#한국어)

This is an unofficial fork of [LAV Filters](https://github.com/Nevcairiel/LAVFilters) 0.83. It changes the
copy-back modes of LAV Video (D3D11 and DXVA2 copy-back) to use less CPU with high resolution video, and it was
made for and tested with PotPlayer on one system: a GeForce GTX 1650 with an older quad-thread CPU, playing
3840x2160 60 fps 12-bit HEVC. It is not affiliated with or supported by the LAV Filters project. Problems with
this fork should not be reported there.

The setup is on the [releases page](https://github.com/simminjo/LAVFilters-PotPlayer/releases/latest). It replaces an installed LAV Filters; to go back, run the setup of
LAV Filters again.

What is different from LAV Filters 0.83:

- **D3D11 copy-back**: the copy from the GPU is started when a frame enters the display queue, so it has
  finished when the frame is delivered. Hardware deinterlacing with the video processor of the GPU.
- **DXVA2 copy-back**: hardware deinterlacing, and a worker which locks the surfaces of queued frames ahead
  of time. HEVC 4:2:0 12-bit on NVIDIA GPUs (needs the FFmpeg patch in `patches/ffmpeg`).
- **"10/12-bit to 8-bit on the GPU"** (option, off by default): for players which take 8-bit video from the
  decoder, the conversion is done on the GPU before the frame is read back, so only half as much data is
  copied. With D3D11 a pixel shader does it, with the same result as the software conversion and blue noise
  dithering which follows the "Dithering Mode" setting. Leave it off if the renderer can use more than 8 bits.
- **"Zero-copy output"** (option, off by default): frames read back from the GPU are handed to the next filter
  as they are, instead of being copied into its buffers. Not every player can deal with this. Turn it off if
  the video is corrupted, freezes, or the player crashes.
- **"PotPlayer: D3D11 native, no video processing"** (option, off by default): PotPlayer connects an external
  decoder to its video transform filter, which takes 8-bit system memory formats only. Behind it the decoder
  always runs in copy-back mode and 10/12-bit video is reduced to 8 bits. With this option the D3D11 decoder
  refuses that filter, PotPlayer connects it to its Direct3D 11 renderer instead, and the decoder runs in
  native mode: the frames stay on the GPU, and 10/12-bit video stays at 10 bits. The video processing of
  PotPlayer (its video filters and effects) is not applied to the video then. Needs the Direct3D 11 renderer
  of PotPlayer and the hardware device set to automatic.
- D3D11 native mode with 12-bit HEVC on GPUs which decode it into P010 surfaces: a connection with P010 is
  accepted for native mode. LAV Filters 0.83 falls back to copy-back there.
- Software prefetching in the copy loops on CPUs without AVX2.
- CUVID and QuickSync are no longer offered in the list of hardware decoders.
- The changes made in LAV Filters after 0.83 are included, except for its updates of FFmpeg and libbluray.

Where it started: on the test system, with D3D11 as the hardware decoder, the 4K 60 fps 12-bit test file played
at less than 20 frames per second in PotPlayer: according to the playback information of the player, hardware
decoding was not in use and the file was decoded in software. Even when the GPU decodes, the official build
reaches 51 frames per second at most there, less than the file needs. With this fork it plays at 60
frames per second without dropped frames (measured with the EVR renderer).

With all of this, the CPU usage of PotPlayer playing the test file went from 20.6% to about 14% on the test
system. All measurements, and what was and was not tested, are in [docs/PERFORMANCE.md](docs/PERFORMANCE.md).

Known limitations: only tested on the one NVIDIA GPU, and the 32-bit build only in a test program. The options
for GPU conversion and zero-copy output only apply to the copy-back modes.

한국어
-----------------------------

[LAV Filters](https://github.com/Nevcairiel/LAVFilters) 0.83의 비공식 포크입니다. LAV Video의 copy-back 방식(D3D11, DXVA2
copy-back)이 고해상도 영상에서 CPU를 덜 쓰도록 고쳤습니다. 팟플레이어에서 쓰려고 만들었고, GeForce GTX 1650과 구형
4스레드 CPU가 달린 PC 한 대에서 3840x2160 60fps 12-bit HEVC 영상으로 검증했습니다. LAV Filters 프로젝트와는 관계가
없으며, 이 포크의 문제는 원본 프로젝트가 아니라 [이 저장소의 이슈](https://github.com/simminjo/LAVFilters-PotPlayer/issues)에
올려 주세요.

**설치 파일은 [릴리스 페이지](https://github.com/simminjo/LAVFilters-PotPlayer/releases/latest)에서 받을 수 있습니다.** 설치하면 기존에 설치된 LAV Filters를
대체하며, 되돌리려면 공식 LAV Filters 설치 파일을 다시 실행하면 됩니다.

LAV Filters 0.83과 다른 점:

- **D3D11 copy-back**: 프레임이 표시 대기열에 들어갈 때 GPU에서 내려받기를 미리 시작해서, 프레임을 넘길 때는 이미
  끝나 있습니다. GPU의 비디오 프로세서를 이용한 하드웨어 디인터레이싱을 지원합니다.
- **DXVA2 copy-back**: 하드웨어 디인터레이싱을 지원하고, 대기 중인 프레임의 표면을 별도 스레드가 미리 잠급니다.
  NVIDIA GPU에서 HEVC 4:2:0 12-bit를 하드웨어로 디코딩합니다(`patches/ffmpeg`의 FFmpeg 패치 필요).
- **"10/12-bit to 8-bit on the GPU"** (옵션, 기본 꺼짐): 디코더에서 8-bit 영상을 받아 가는 플레이어를 위해, 프레임을
  내려받기 전에 GPU에서 8-bit로 변환합니다. 복사할 데이터가 절반으로 줄어듭니다. D3D11에서는 픽셀 셰이더가 변환하며,
  결과는 소프트웨어 변환과 같고 블루 노이즈 디더링을 씁니다("Dithering Mode" 설정을 따릅니다). 렌더러가 8-bit보다 높은
  비트 심도를 쓸 수 있다면 꺼 두세요.
- **"Zero-copy output"** (옵션, 기본 꺼짐): GPU에서 내려받은 프레임을 다음 필터의 버퍼로 복사하지 않고 그대로
  넘깁니다. 모든 플레이어가 이 방식을 처리할 수 있는 것은 아닙니다. 화면이 깨지거나 멈추거나 플레이어가 종료되면
  끄세요.
- **"PotPlayer: D3D11 native, no video processing"** (옵션, 기본 꺼짐): 팟플레이어는 외부 디코더를 자신의 영상 변환
  필터에 연결하는데, 이 필터는 8-bit 시스템 메모리 포맷만 받습니다. 그래서 디코더는 항상 copy-back으로 동작하고
  10/12-bit 영상은 8-bit로 줄어듭니다. 이 옵션을 켜면 D3D11 디코더가 그 필터와의 연결을 거절하고, 팟플레이어가
  디코더를 Direct3D 11 렌더러에 직접 연결해서 native 방식으로 동작합니다. 프레임이 GPU에 남아 있고 10/12-bit 영상이
  10-bit로 유지됩니다. 대신 팟플레이어의 영상 처리(영상 필터와 효과)는 적용되지 않습니다. 팟플레이어의
  Direct3D 11 렌더러를 쓰고, 하드웨어 장치가 자동(Automatic)일 때만 동작합니다.
- 12-bit HEVC를 P010 표면으로 디코딩하는 GPU에서의 D3D11 native: P010으로 연결되면 native로 동작합니다.
  LAV Filters 0.83은 이 경우 copy-back으로 내려갑니다.
- AVX2가 없는 CPU에서 복사 루프에 소프트웨어 프리페치를 씁니다.
- 하드웨어 디코더 목록에서 CUVID와 QuickSync를 뺐습니다.
- LAV Filters가 0.83 이후에 넣은 변경을 포함합니다. FFmpeg와 libbluray 갱신은 제외했습니다.

시작한 계기: 테스트 PC(GTX 1650)에서 하드웨어 디코더를 D3D11로 두면 4K 60fps 12-bit 테스트 영상이 팟플레이어에서
20fps도 나오지 않았습니다. 팟플레이어의 재생 정보로 보면 하드웨어 가속이 걸리지 않고 소프트웨어 디코딩으로
돌아가 있었습니다. GPU가 디코딩하는 경우에도 공식 빌드는 이 PC에서 이 영상을 최대 51fps로밖에 처리하지 못해
영상이 요구하는 60fps에 못 미칩니다. 이 포크에서는 프레임 드롭 없이
60fps로 재생됩니다(EVR 렌더러로 측정).

테스트 PC에서 팟플레이어의 CPU 사용률은 테스트 영상 재생 기준 20.6%에서 약 14%로 내려갔습니다.

| 구성 (3840x2160 60fps 12-bit HEVC, D3D11 copy-back) | 팟플레이어 CPU 사용률 |
|---|---|
| 새 옵션을 모두 끈 상태 | 20.6% |
| GPU 8-bit 변환 + 복사 프리페치 | 17.2 ~ 18.9% |
| 위에 더해 Zero-copy output | 14.6 ~ 15.2% |
| 같은 구성, 픽셀 셰이더 변환 | 12.3 ~ 16.2% (평균 13.8%) |

공식 0.83 빌드와 비교하면 같은 영상의 D3D11 copy-back 최대 처리 속도가 51.3fps에서 80.8fps로, 프레임당 CPU 시간이
19.5ms에서 12.6ms로 바뀌었습니다(새 옵션을 쓰지 않은 상태). 전체 측정 기록과 검증한 범위, 검증하지 못한 범위는
[docs/PERFORMANCE.md](docs/PERFORMANCE.md)(영문)에 있습니다.

알려진 한계: 한 종류의 NVIDIA GPU에서만 검증했습니다. 32-bit 빌드는 테스트 프로그램으로만 확인했습니다. GPU 변환과
Zero-copy output 옵션은 copy-back 방식에만 적용됩니다.

The original readme follows.

LAV Filters - ffmpeg based DirectShow Splitter and Decoders
=============================

LAV Filters are a set of DirectShow filters based on the libavformat and libavcodec libraries
from the ffmpeg project, which will allow you to play virtually any format in a DirectShow player.

The filters are still under development, so not every feature is finished, or every format supported.

Install
-----------------------------
- Unpack
- Register (install_*.bat files)
	Registering requires administrative rights, and an elevated shell ("Run as Administrator")

Using it
-----------------------------
By default, the splitter will register for all media formats that have been
tested and found working at least partially.
This currently includes (but is not limited to)
	MKV/WebM, AVI, MP4/MOV, TS/M2TS/MPG, FLV, OGG

However, some other splitters register in a "bad" way and force all players
to use them. The Haali Media Splitter is one of those, and to give priority
to the LAVFSplitter you have to either uninstall Haali or rename its .ax file
at least temporarily.

The Audio and Video Decoder will register with relatively high merit, which should make
it the preferred decoder by default. Most players offer a way to choose the preferred
decoder however.

Automatic Stream Selection
-----------------------------
LAV Splitter offers different ways to pre-select streams when opening a file.
The selection of video streams is not configurable, and LAV Splitter will quite simply
pick the one with the best quality.

Audio stream selection offers some flexibility, specifically you can configure your preferred languages.
The language configuration is straightforward. Just enter a list of 3-letter language codes (ISO 639-2),
separated by comma or space.

For example: `eng ger fre`. This would try to select a stream matching one of these languages,
in the order you specified them. First, check if an English track is present, and only if not,
go to German, and after that, go to French.

If multiple audio tracks match one language, the choice is based on the quality. The primary attribute here
is the number of channels, and after that is the codec used. PCM and lossless codecs have a higher priority
than lossy codecs.

Subtitle selection offers the most flexibility.
There are 4 distinct modes of subtitle selection.

#### No Subtitles
This mode is simple, by default subtitles will be off.

#### Only Forced Subtitles
This mode will only pre-select subtitles flagged with the "forced" flag. It'll also obey the language preferences, of course.

#### Default
The default mode will select subtitles matching your language preference. If there is no match, or you didn't configure
languages, no subtitles will be activated. In addition, subtitles flagged "default" or "forced" will always be used.

#### Advanced
The advanced mode lets you write your own combinations of rules with a special syntax. It also allows selecting subtitles
based on the audio language of the file.

The base syntax is simple, it always requires a pair of audio and subtitle language, separated by a colon, for example: `eng:ger`
In this example, LAV Splitter would select German subtitles if English audio was found.

Instead of language codes, the advanced mode supports two special cases: `*` and `off`.
When you specify `*` for a language code, it'll match everything. For example `*:eng`  will activate English subtitles, independent
of the audio language. The reverse is also possible: `eng:*` will activate any subtitles when the audio is English.

The "off" flag is only valid for the subtitle language, and it instructs LAV Splitter to turn the subtitles off.
So "eng:off" means that when the audio is English, the subtitles will be deactivated.

Additionally to the syntax above, the following flags can be appended to the subtitle token separated by a pipe symbol (`|`):
 - `d` for default subtitles
 - `f` for forced subtitles
 - `h` for hearing impaired
 - `n` for normal streams (not default, forced, or impaired).

In addition, you can also check for the absence of flags by preceding the flags with a `!`.
The advanced rules can be combined into a complete logic for subtitle selection by just appending them, separated with a comma or a space.
The rules will always be parsed from left to right, the first match taking precedence.

Finally, the rules can match the name of a stream, with some limitations. Only single words can be matched, as spaces are a separator for the next token.
A text match can be added to the end of the token with a `@` sign.

Example: (basic flag usage)
- `*:*|f`
  - On any audio language, load any subtitles that are flagged forced.

Example: (basic ruleset)
- `eng:eng|f eng:ger|f eng:off *:eng *:ger`
  - If the audio is English, load an English or a German forced subtitle track, otherwise, turn subtitles off.
  - If the audio is not English, load English or German subtitles.

Example: (flag usage with negation)
- `jpn:ger|d!f`
  - In the Japanese language, load German subtitles that have the default-flag but not together with forced-flag.
  - This is useful when you have files where the default and forced flags are set together.

Example: (advanced ruleset for files with multiple audio and subtitle-tracks)
- `jpn:ger|d!f  jpn:ger|!f  jpn:ger  ger:ger|f  ger:eng|f  ger:*|f`
  - On Japanese audio, try to load German full subs (default but not forced), then unforced, and at last any german subs if there are no unforced subs.
  - On German audio load only forced subs in the following order: German, English, any.

Example: (text match)
- `*:eng@Forced`
  - On any audio, select english subtitle streams with "Forced" in the stream title.

Compiling
-----------------------------
Compiling is pretty straightforward using VS2022 (included project files).
Older versions of Visual Studio are not officially supported, but may still work.

It does, however, require that you build your own FFmpeg.
FFmpeg is included as part of the repository in a submodule, pointing to a custom
fork of FFmpeg with various patches for improved compatibility with LAV and DirectShow.

A script is provided to compile FFmpeg using MSYS2 with MINGW/GCC or MSVC.

The custom fork of FFmpeg can be found here:
https://gitea.1f0.de/LAV/FFmpeg

libbluray is compiled with the MSVC project files, however, as with FFmpeg a custom
version is used, which is also linked as a Git submodule.

You can get find the custom version of libbluray here:
https://gitea.1f0.de/LAV/libbluray

Feedback
-----------------------------
This is a fork. Please report problems with it here, and not to the LAV Filters project:
https://github.com/simminjo/LAVFilters-PotPlayer/issues

The original project, which this fork is not part of:
https://github.com/Nevcairiel/LAVFilters
