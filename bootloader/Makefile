NASM    ?= nasm
SRC     := src
BUILD   := build

ifeq ($(if $(filter stub,$(GAME)),,$(wildcard $(SRC)/game.asm)),)
GAME_SRC   := $(SRC)/game_stub.asm
GAME_FLAGS := -DUSE_GAME_STUB
else
GAME_SRC   := $(SRC)/game.asm
GAME_FLAGS :=
endif

STAGE2_DEPS := $(SRC)/stage2.asm $(SRC)/sha256.asm $(GAME_SRC) FORCE

.PHONY: all clean test-vbr test dos
WORK ?= /root/zpd-sandbox/work-loader
all: $(BUILD)/stage1.bin $(BUILD)/stage2.bin
	@echo "stage1: $$(wc -c < $(BUILD)/stage1.bin) bytes, stage2: $$(wc -c < $(BUILD)/stage2.bin) bytes (game: $(GAME_SRC))"

.PHONY: FORCE
FORCE:

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/stage1.bin: $(SRC)/stage1.asm | $(BUILD)
	$(NASM) -f bin -I $(SRC)/ -o $@ $<
	@test $$(wc -c < $@) -eq 446 || { echo "stage1.bin must be exactly 446 bytes"; rm -f $@; exit 1; }

$(BUILD)/stage2.bin: $(STAGE2_DEPS) | $(BUILD)
	$(NASM) -f bin -I $(SRC)/ $(GAME_FLAGS) -o $@ $(SRC)/stage2.asm
	@test $$(wc -c < $@) -le 16384 || { echo "stage2.bin exceeds 16384 bytes"; rm -f $@; exit 1; }

# DOS installer and password tool (OpenWatcom v2, see dos/README.md)
dos: $(BUILD)/stage1.bin $(BUILD)/stage2.bin
	$(MAKE) -C dos BUILD=$(abspath $(BUILD))

# test-vbr: $(BUILD)/test_vbr.bin
# $(BUILD)/test_vbr.bin: tests/test_vbr.asm | $(BUILD)
# 	$(NASM) -f bin -o $@ $<

# test:
# 	$(MAKE) all test-vbr BUILD=$(WORK)/build
# 	ZPD_BUILD=$(WORK)/build python3 tests/run_qemu_test.py $(WORK) $(WORK)/e2e-screens $(SCENARIOS)

clean:
	rm -rf $(BUILD)
