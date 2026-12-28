# ---------------------------------------------------------------------------
# Makefile — nvme.device for AmigaOS 4.1 Final Edition
#
# Requires the AmigaOS 4 cross-toolchain (ppc-amigaos-gcc).  The easiest
# way to get one is the public Docker image:
#
#   docker run --rm -v "$(pwd):/src" -w /src \
#       walkero/amigagccondocker:os4-gcc11 sh -c "make clean && make all"
#
# Targets:
#
#   make          — release build: build/nvme.device, build/test_nvme
#                   (DPRINTF compiled out; only the startup banner prints)
#   make debug    — debug build:   build/nvme.device.debug,
#                                  build/test_nvme.debug
#                   (DPRINTF active, banner notes "DEBUG build")
#   make all      — both of the above in one invocation
#
#   make deploy        — copy release driver + tools to $(DEPLOY_DIR)
#   make deploy-debug  — copy debug driver + tools to $(DEPLOY_DIR)
#                        (driver always lands as nvme.device regardless of
#                        flavour, so Kickstart staging is unchanged)
#
#   DEPLOY_DIR defaults to ./deploy.  Override with:
#       make deploy DEPLOY_DIR=/some/other/path
#
# BUILD_DATE and BUILD_TIME are re-stamped on every compile so the runtime
# banner identifies the exact build.
# ---------------------------------------------------------------------------

CC = ppc-amigaos-gcc

# Dynamic build stamp
BUILD_DATE := $(shell date +"%d.%m.%Y")
BUILD_TIME := $(shell date +"%H:%M:%S")

# SMART / Health Information periodic refresh.  On by default;
# override with `make NO_SMART=1` to drop the SMART admin-command path.
SMART_FLAG := -DENABLE_SMART
ifeq ($(NO_SMART),1)
    SMART_FLAG :=
endif

# Cache-inhibited rings via IMMU->SetMemoryAttrs (hash-MMU platforms only,
# readback-gated).  Off by default: the per-access flush path is correct
# everywhere and changes fewer variables on first real-hardware runs.
# Enable with `make RING_CI=1`.  See include/nvme_mmu.h.
RING_CI_FLAG :=
ifeq ($(RING_CI),1)
    RING_CI_FLAG := -DNVME_RING_CI
endif

COMMON_CFLAGS = -O2 -Wall -I./include \
                -fno-tree-loop-distribute-patterns \
                -DBUILD_DATE='"$(BUILD_DATE)"' \
                -DBUILD_TIME='"$(BUILD_TIME)"' \
                $(SMART_FLAG) $(RING_CI_FLAG)

LDFLAGS = -nostartfiles

# Paths ---------------------------------------------------------------------
BUILD_DIR  = build
REL_DIR    = $(BUILD_DIR)/release
DBG_DIR    = $(BUILD_DIR)/debug
REL_TARGET = $(BUILD_DIR)/nvme.device
# The same driver without the mounter.library announce (src/mount.c).
NOAUTO_TARGET = $(BUILD_DIR)/nvme.device.noautomount
NOAUTO_MOUNT_OBJ = $(REL_DIR)/mount.noauto.o
# Test variant: every transfer through the bounce buffers, no direct DMA.
BOUNCE_TARGET = $(BUILD_DIR)/nvme.device.bounce
BOUNCE_SWAP   = nvme/nvme_io nvme/nvme_admin device Init
BOUNCE_OBJS   = $(patsubst %,$(REL_DIR)/%.bounce.o,$(BOUNCE_SWAP))
DBG_TARGET = $(BUILD_DIR)/nvme.device.debug
REL_TEST   = $(BUILD_DIR)/test_nvme
DBG_TEST   = $(BUILD_DIR)/test_nvme.debug
REL_STATS  = $(BUILD_DIR)/nvme_stats
DBG_STATS  = $(BUILD_DIR)/nvme_stats.debug
REL_STRESS = $(BUILD_DIR)/stress_nvme
REL_PERSIST = $(BUILD_DIR)/persist_nvme
REL_REGRESS = $(BUILD_DIR)/regress_nvme
REL_M68K   = $(BUILD_DIR)/m68k_nvme

DEPLOY_DIR ?= ./deploy

DIST_DIR   = $(BUILD_DIR)/dist
DIST_NAME  = nvme
DIST_STAGE = $(DIST_DIR)/$(DIST_NAME)
DIST_LHA   = $(BUILD_DIR)/$(DIST_NAME).lha

# Docker image used for the LHA packer (lha is not always on the host).
DOCKER_IMAGE     ?= walkero/amigagccondocker:os4-gcc11

# Sources -------------------------------------------------------------------
SRC = src/device.c src/Init.c src/Open.c src/Close.c src/Expunge.c src/BeginIO.c \
      src/unit_discovery.c src/unit_task.c src/mount.c \
      src/nvme/nvme_init.c src/nvme/nvme_io.c src/nvme/nvme_admin.c src/nvme/nvme_irq.c \
      src/pci/pci_discovery.c src/pci/platform_detect.c \
      src/scsi_cmds/scsi_ata_passthrough.c src/scsi_cmds/scsi_log_sense.c \
      src/scsi_cmds/scsi_unmap.c src/scsi_cmds/scsi_mode.c \
      src/nvme_mmu.c src/nvme_dma.c src/nvme_status.c src/nvme_leak.c src/nvme_stats.c \
      src/compat.c

REL_OBJ = $(patsubst src/%.c, $(REL_DIR)/%.o, $(SRC))
DBG_OBJ = $(patsubst src/%.c, $(DBG_DIR)/%.o, $(SRC))

.PHONY: all release debug clean deploy deploy-debug dist dist-lha

# Default target builds both flavours so you always get a matched pair.
all: release debug

release: $(REL_TARGET) $(NOAUTO_TARGET) $(BOUNCE_TARGET) $(REL_TEST) $(REL_STATS) $(REL_STRESS) $(REL_PERSIST) $(REL_REGRESS) $(REL_M68K)

debug: $(DBG_TARGET) $(DBG_TEST) $(DBG_STATS)

# Release link --------------------------------------------------------------
$(REL_TARGET): $(REL_OBJ)
	$(CC) $^ -o $@ $(LDFLAGS)

# Same objects in the same order, only mount.o swapped.
$(NOAUTO_MOUNT_OBJ): src/mount.c
	@mkdir -p $(dir $@)
	$(CC) $(COMMON_CFLAGS) -DNVME_NO_AUTOMOUNT -c $< -o $@

$(NOAUTO_TARGET): $(REL_OBJ) $(NOAUTO_MOUNT_OBJ)
	$(CC) $(patsubst $(REL_DIR)/mount.o,$(NOAUTO_MOUNT_OBJ),$(REL_OBJ)) -o $@ $(LDFLAGS)

# Same objects in the same order, the BOUNCE_SWAP ones compiled again
# (device.c and Init.c only for the version string).
$(REL_DIR)/%.bounce.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(COMMON_CFLAGS) -DNVME_ALL_BOUNCE -c $< -o $@

$(BOUNCE_TARGET): $(REL_OBJ) $(BOUNCE_OBJS)
	$(CC) $(foreach o,$(REL_OBJ),$(if $(filter $(o),$(patsubst %,$(REL_DIR)/%.o,$(BOUNCE_SWAP))),$(o:.o=.bounce.o),$(o))) -o $@ $(LDFLAGS)

$(REL_TEST): tests/test_nvme.c $(REL_TARGET)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) $< -o $@ -lauto

$(REL_STATS): tests/nvme_stats.c $(REL_TARGET)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) $< -o $@ -lauto

$(REL_STRESS): tests/stress_nvme.c $(REL_TARGET)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) $< -o $@ -lauto

$(REL_PERSIST): tests/persist_nvme.c $(REL_TARGET)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) $< -o $@ -lauto

$(REL_REGRESS): tests/regress_nvme.c $(REL_TARGET)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) $< -o $@ -lauto

$(REL_M68K): tests/m68k_nvme.c $(REL_TARGET)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) $< -o $@ -lauto

# Debug link ----------------------------------------------------------------
$(DBG_TARGET): $(DBG_OBJ)
	$(CC) $^ -o $@ $(LDFLAGS)

$(DBG_TEST): tests/test_nvme.c $(DBG_TARGET)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) -DDEBUG $< -o $@ -lauto

$(DBG_STATS): tests/nvme_stats.c $(DBG_TARGET)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) -DDEBUG $< -o $@ -lauto

# Per-variant compile rules -------------------------------------------------
$(REL_DIR)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(COMMON_CFLAGS) -c $< -o $@

$(DBG_DIR)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(COMMON_CFLAGS) -DDEBUG -c $< -o $@

# Deploy --------------------------------------------------------------------
# Note: deploy targets are plain `cp` and are intended to be run from the
# host shell (outside Docker) — they do not require the PPC toolchain.
deploy: $(REL_TARGET) $(REL_TEST) $(REL_STATS)
	@mkdir -p $(DEPLOY_DIR)
	cp -f $(REL_TARGET) $(DEPLOY_DIR)/nvme.device
	cp -f $(REL_TEST)   $(DEPLOY_DIR)/test_nvme
	cp -f $(REL_STATS)  $(DEPLOY_DIR)/nvme_stats
	@echo "Deployed release build to $(DEPLOY_DIR)/"

deploy-debug: $(DBG_TARGET) $(DBG_TEST) $(DBG_STATS)
	@mkdir -p $(DEPLOY_DIR)
	cp -f $(DBG_TARGET) $(DEPLOY_DIR)/nvme.device
	cp -f $(DBG_TEST)   $(DEPLOY_DIR)/test_nvme
	cp -f $(DBG_STATS)  $(DEPLOY_DIR)/nvme_stats
	@echo "Deployed DEBUG build to $(DEPLOY_DIR)/ (lands as nvme.device)"

# Distribution ---------------------------------------------------------------
#
# `make dist` stages a release drawer under $(DIST_DIR)/nvme/ — both
# driver flavours, the test program, the stats monitor, the OS
# Installation Utility wizard, the plain-text readme, and a
# diskboot.config sample.
#
# The installer is the Installation Utility wizard: installer/ carries
# the committed install.py (+ locale module), pre-generated from
# installer/nvme_installer_fixture.py.  install.py.info's default tool
# is the Installation Utility, so the wizard launches from a Workbench
# double-click with the drawer as current directory.  drawer.info
# becomes the archive-root drawer icon.
#
# `make dist-lha` packs the staged drawer + its drawer icon into an
# LHA.  Uses host lha when available, otherwise runs lha inside the
# toolchain Docker image.
dist: release debug nvme.readme diskboot.config.sample
	@echo "=== Staging distribution tree in $(DIST_DIR) ==="
	@rm -rf $(DIST_STAGE)
	@mkdir -p $(DIST_STAGE)/content
	cp -f $(REL_TARGET)             $(DIST_STAGE)/content/nvme.device
	cp -f $(REL_STATS)              $(DIST_STAGE)/content/nvme_stats
	cp -f $(DBG_TARGET)             $(DIST_STAGE)/nvme.device.debug
	cp -f $(NOAUTO_TARGET)          $(DIST_STAGE)/nvme.device.noautomount
	cp -f $(BOUNCE_TARGET)          $(DIST_STAGE)/nvme.device.bounce
	cp -f $(REL_TEST)               $(DIST_STAGE)/test_nvme
	cp -f installer/install.py             $(DIST_STAGE)/install.py
	cp -f installer/install.py.info        $(DIST_STAGE)/install.py.info
	cp -f installer/NVMeInstallerLocale.py $(DIST_STAGE)/NVMeInstallerLocale.py
	cp -f installer/drawer.info            $(DIST_DIR)/$(DIST_NAME).info
	cp -f nvme.readme               $(DIST_STAGE)/nvme.readme
	cp -f diskboot.config.sample    $(DIST_STAGE)/diskboot.config.sample
	@rm -f $(DIST_DIR)/nvme.readme
	@echo ""
	@echo "Staged contents:"
	@find $(DIST_STAGE) $(DIST_DIR)/$(DIST_NAME).info -type f | sort
	@echo ""
	@echo "Run 'make dist-lha' to pack into $(DIST_LHA)."

dist-lha: dist
	@echo "=== Packing $(DIST_LHA) ==="
	@rm -f $(DIST_LHA)
	@if command -v lha >/dev/null 2>&1; then \
	    (cd $(DIST_DIR) && lha ao5q ../../$(DIST_LHA) $(DIST_NAME) $(DIST_NAME).info); \
	else \
	    echo "lha not on PATH — packing inside Docker"; \
	    docker run --rm -v "$(CURDIR):/work" -w /work/$(DIST_DIR) $(DOCKER_IMAGE) \
	        sh -c 'lha ao5q /work/$(DIST_LHA) $(DIST_NAME) $(DIST_NAME).info'; \
	fi
	@ls -la $(DIST_LHA)

clean:
	rm -rf $(BUILD_DIR)
