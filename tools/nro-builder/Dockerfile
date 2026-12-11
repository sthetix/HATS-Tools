# Official devkitA64 toolchain plus the libnx and newlib versions HATS Tools is
# built with. The base image is updated independently; the two libraries below
# are pinned only by when this image is built.
FROM devkitpro/devkita64:latest

RUN apt-get update \
 && apt-get install -y --no-install-recommends ccache texinfo \
 && rm -rf /var/lib/apt/lists/*

# latest libnx and the iosupport newlib branch, installed over the image.
RUN git clone --depth 1 -b iosupport https://github.com/R-YaTian/newlib.git /tmp/newlib \
 && cd /tmp/newlib && bash build-libgloss-local.sh \
 && git clone --depth 1 --recurse-submodules https://github.com/switchbrew/libnx.git /tmp/libnx \
 && make -C /tmp/libnx install -j$(nproc) \
 && rm -rf /tmp/newlib /tmp/libnx
