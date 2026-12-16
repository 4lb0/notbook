# notbook — Alpine + MuPDF + SDL2 para la HP Mini (Atom N270)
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
IMAGE    := notbook-build-$(ARCH)
HERE     := $(abspath .)
CACHE    := notbook-cache-$(ARCH)

DOCKER_RUN := docker run --rm --platform $(PLATFORM) \
  -v $(HERE):/notbook:ro -v $(HERE)/out:/out \
  -v $(CACHE):/cache \
  -e ALPINE_BRANCH=$(ALPINE_BRANCH) -e ZSTD_LEVEL=$(ZSTD_LEVEL)

.PHONY: image iso iso-debug data all run run-headless preview dev-image sync-daemon shell clean

image:
	docker build --platform $(PLATFORM) -t $(IMAGE) .

iso: image
	mkdir -p out
	$(DOCKER_RUN) $(IMAGE) /notbook/scripts/build-iso.sh

# ISO SOLO para depuración/desarrollo: red automática + sshd root con la
# clave pública de esta máquina (~/.ssh/id_ed25519.pub). No usar en producción.
iso-debug: image
	mkdir -p out
	@if [ -f "$$HOME/.ssh/id_ed25519.pub" ]; then cp "$$HOME/.ssh/id_ed25519.pub" out/debug_authorized_keys; \
	  else echo "WARN: falta ~/.ssh/id_ed25519.pub"; fi
	$(DOCKER_RUN) -e DEBUG_SSH=1 $(IMAGE) /notbook/scripts/build-iso.sh

data: image
	mkdir -p out
	$(DOCKER_RUN) $(IMAGE) /notbook/scripts/build-data.sh

all: iso data

run:
	scripts/run-qemu.sh

run-headless:
	HEADLESS=1 scripts/run-qemu.sh

# Preview rápido de la UI en Docker, sin regenerar ISO ni arrancar QEMU:
#   make preview                 -> todas las vistas en out/preview/out/*.png
#   make preview STATE=reader THEME=2
STATE ?= all
THEME ?= 0
dev-image:
	docker build -f Dockerfile.dev -t notbook-dev .

preview:
	scripts/preview.sh "$(STATE)" "$(THEME)"

shell: image
	$(DOCKER_RUN) -it $(IMAGE) bash

clean:
	rm -rf out/*.iso out/data.img out/serial.log out/*.ppm out/*.png
