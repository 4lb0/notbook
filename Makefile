# ereader — Alpine + MuPDF + SDL2 para la HP Mini (Atom N270)
#
#   make iso        construye ISO + app + initramfs (Docker, linux/386)
#   make data       construye disco de datos ext4 (out/data.img)
#   make all        iso + data
#   make run        levanta QEMU visible con ISO + data.img
#   make run-headless  QEMU sin ventana (para tests / screenshots)
#   make clean
ARCH       ?= x86
ALPINE_BRANCH ?= edge
ZSTD_LEVEL ?= 12

PLATFORM := linux/386
IMAGE    := ereader-build-$(ARCH)
HERE     := $(abspath .)
CACHE    := ereader-cache-$(ARCH)

DOCKER_RUN := docker run --rm --platform $(PLATFORM) \
  -v $(HERE):/ereader:ro -v $(HERE)/out:/out \
  -v $(CACHE):/cache \
  -e ALPINE_BRANCH=$(ALPINE_BRANCH) -e ZSTD_LEVEL=$(ZSTD_LEVEL)

.PHONY: image iso data all run run-headless sync-daemon shell clean

image:
	docker build --platform $(PLATFORM) -t $(IMAGE) .

iso: image
	mkdir -p out
	$(DOCKER_RUN) $(IMAGE) /ereader/scripts/build-iso.sh

data: image
	mkdir -p out
	$(DOCKER_RUN) $(IMAGE) /ereader/scripts/build-data.sh

all: iso data

run:
	scripts/run-qemu.sh

run-headless:
	HEADLESS=1 scripts/run-qemu.sh

shell: image
	$(DOCKER_RUN) -it $(IMAGE) bash

clean:
	rm -rf out/*.iso out/data.img out/serial.log out/*.ppm out/*.png
