FROM alpine:edge
RUN apk add --no-cache apk-tools squashfs-tools xorriso syslinux mtools dosfstools \
      e2fsprogs coreutils findutils tar zstd bash util-linux \
      build-base pkgconf mupdf-dev sdl2-dev sdl2_ttf-dev openjpeg-dev
WORKDIR /notbook
