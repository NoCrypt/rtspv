#!/bin/sh
# Builds a trimmed static FFmpeg (RTSP + h264/hevc + VAAPI only), then rtspv.
# Needs: gcc make pkg-config libva wayland wayland-protocols
set -e
V=n7.1
[ -d FFmpeg-$V ] || { curl -L https://codeload.github.com/FFmpeg/FFmpeg/tar.gz/refs/tags/$V | tar xz; }
P=$PWD/ffbuild
if [ ! -f $P/lib/libavcodec.a ]; then
  (cd FFmpeg-$V && ./configure --prefix=$P --disable-everything --disable-all --disable-autodetect \
    --disable-doc --disable-programs --disable-debug --enable-small --enable-static --disable-shared \
    --enable-avcodec --enable-avformat --enable-avutil --enable-network \
    --enable-protocol=tcp,udp,rtp,file --enable-demuxer=rtsp,rtp,sdp --enable-muxer=rtp \
    --enable-decoder=h264,hevc --enable-parser=h264,hevc --enable-vaapi \
    --enable-hwaccel=h264_vaapi,hevc_vaapi --enable-pic \
    --disable-swscale --disable-swresample --disable-avfilter --disable-avdevice --disable-x86asm \
  && make -j$(nproc) && make install)
fi

WP=$(pkg-config --variable=pkgdatadir wayland-protocols)
mkdir -p protocol
if [ ! -f protocol/xdg-shell-client-protocol.c ]; then
  wayland-scanner client-header "$WP/stable/xdg-shell/xdg-shell.xml" protocol/xdg-shell-client-protocol.h
  wayland-scanner private-code "$WP/stable/xdg-shell/xdg-shell.xml" protocol/xdg-shell-client-protocol.c
fi
if [ ! -f protocol/viewporter-client-protocol.c ]; then
  wayland-scanner client-header "$WP/stable/viewporter/viewporter.xml" protocol/viewporter-client-protocol.h
  wayland-scanner private-code "$WP/stable/viewporter/viewporter.xml" protocol/viewporter-client-protocol.c
fi
if [ ! -f protocol/linux-dmabuf-unstable-v1-client-protocol.c ]; then
  wayland-scanner client-header "$WP/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml" protocol/linux-dmabuf-unstable-v1-client-protocol.h
  wayland-scanner private-code "$WP/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml" protocol/linux-dmabuf-unstable-v1-client-protocol.c
fi

export PKG_CONFIG_PATH=$P/lib/pkgconfig
gcc -Os -ffunction-sections -fdata-sections -Wall -o rtspv rtspv.c protocol/*.c \
  $(pkg-config --cflags --static libavformat libavcodec libavutil) -Wl,--gc-sections \
  -Wl,--start-group $(pkg-config --libs --static libavformat libavcodec libavutil) -Wl,--end-group \
  -lva -lva-drm -lwayland-client -lm -lpthread
strip -s rtspv
