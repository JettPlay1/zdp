# DOS tools BOOTINST.EXE and CHPASS.EXE (OpenWatcom v2, 16-bit DOS, small model).
# Sources: bootinst/, chpass/ and the shared common/.
# Usually called as `make dos` from bootloader/, which builds stage1/stage2 first.
# Needs WATCOM, PATH=$WATCOM/binl64:$PATH and INCLUDE=$WATCOM/h (see README.md).

BUILD   ?= ../build
OUT     := $(BUILD)/dos
CC      := wcc
LINK    := wlink
# -0: 8086 code, -ms: small model, -os: optimise for size
CFLAGS  := -zq -bt=dos -ms -0 -os -s -wx -we -Icommon -Ibootinst -Ichpass -I$(OUT)

COMMON_OBJ   := $(OUT)/disk.obj $(OUT)/ui.obj $(OUT)/config.obj
BOOTINST_OBJ := $(OUT)/bootinst.obj $(COMMON_OBJ)
CHPASS_OBJ   := $(OUT)/chpass.obj $(OUT)/sha256.obj $(OUT)/entropy.obj $(COMMON_OBJ)

vpath %.c common bootinst chpass

.PHONY: all clean
all: $(OUT)/BOOTINST.EXE $(OUT)/CHPASS.EXE
	@ls -l $^

$(OUT):
	mkdir -p $(OUT)

# stage1.bin / stage2.bin as C arrays for BOOTINST (generated, not in the repo)
$(OUT)/stage%.h: $(BUILD)/stage%.bin | $(OUT)
	cd $(BUILD) && xxd -i stage$*.bin > dos/stage$*.h

$(OUT)/%.obj: %.c $(wildcard */*.h) | $(OUT)
	$(CC) $(CFLAGS) -fo=$@ $<

$(OUT)/bootinst.obj: $(OUT)/stage1.h $(OUT)/stage2.h

$(OUT)/BOOTINST.EXE: $(BOOTINST_OBJ)
	$(LINK) option quiet system dos name $@ file { $^ }

$(OUT)/CHPASS.EXE: $(CHPASS_OBJ)
	$(LINK) option quiet system dos name $@ file { $^ }

clean:
	rm -rf $(OUT)
