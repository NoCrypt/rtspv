# rtspv

[![ci](https://github.com/NoCrypt/rtspv/actions/workflows/ci.yml/badge.svg)](https://github.com/NoCrypt/rtspv/actions/workflows/ci.yml)

Minimal native Wayland RTSP viewer. Software decode by default; `--vaapi`
uses VAAPI with zero-copy DMA-BUF presentation. Linux/Wayland only.

Runtime: a Wayland compositor plus `libva`, `libva-drm`, and
`libwayland-client`.

## Build

```sh
./build.sh
```

The first build downloads and builds a trimmed static FFmpeg 7.1, so it takes
a while. Requires `wayland`, `wayland-protocols`, `libva`, and `libva-drm`.

## Configure

Create `rtspv.conf` next to the `rtspv` binary:

```conf
rtsp://user:pass@camera/stream
max_channel = 6
# optional: transport = udp
```

The file contains credentials; keep it private. The URL can also be passed as
the first argument or through `RTSP_URL`.

## Run

```sh
./rtspv            # software decode
./rtspv --vaapi    # VAAPI + DMA-BUF
./rtspv udp        # RTP over UDP
```

Keys: `0`–`9` select the channel directly, arrows and the mouse wheel cycle
channels `1..max_channel`, and `q`/`Esc` quits.

Tagged `vX.Y.Z` releases are built by CI; Linux x86_64 binaries are attached
to the GitHub releases.
