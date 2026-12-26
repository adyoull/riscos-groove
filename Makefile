# Groove: a music studio for RISC OS.
# Built with riscos-crossdev (GCCSDK GCC 10.2, UnixLib), like the other
# ports: point RCD_DIR at a checkout of a tagged release.
#
#   make            out/groove (ELF), the checks, out/!Groove, out/Groove.zip
#   make test       the Linux tests: engine, interrupt handler, Wimp front end
#   make shots      rendered screenshots of the front end (out/screenshots)
#   make demo       out/demo.wav: the demo song, bounced by the engine
#   make clean
RCD_DIR ?= ../riscos-crossdev
-include $(RCD_DIR)/riscos.mk
.DEFAULT_GOAL := all

ENGINE := engine/song.c engine/engine.c engine/loops.c engine/files.c engine/audioin_null.c \
          engine/gm.c engine/midifile.c engine/history.c engine/place.c engine/maestro.c \
          engine/unzip.c engine/xml.c engine/score.c engine/mscx.c engine/musicxml.c engine/musicxml_out.c engine/notation.c engine/engrave.c engine/glyphs.c engine/raster.c
# SoftMIDI's library (third_party/softmidi/VERSION): SoundFont sounds.
SM := third_party/softmidi
SOFTMIDI := $(SM)/src/midisynth.c $(SM)/src/output.c $(SM)/src/output_ssb.c $(SM)/src/output_dr.c
SM_INC := -I$(SM)/include -I$(SM)/third_party/TinySoundFont
RISCOS := riscos/main.c riscos/arrange.c riscos/editor.c riscos/browser.c riscos/keys.c \
          riscos/savebox.c riscos/gfx.c riscos/sound.c riscos/layout.c riscos/startlog.c riscos/midiin.c riscos/score.c
HEADERS := engine/groove.h engine/place.h engine/score.h engine/xml.h engine/unzip.h engine/notation.h engine/engrave.h engine/glyphs.h engine/raster.h engine/audioin.h engine/gm_internal.h riscos/app.h riscos/gfx.h riscos/layout.h $(SM)/include/midisynth.h $(SM)/src/midisynth_internal.h $(SM)/third_party/TinySoundFont/tsf.h
OUT := out

all: $(OUT)/Groove.zip
check: checks test

# --- RISC OS build ---------------------------------------------------------------
RO_OBJS := $(patsubst %.c,$(OUT)/ro/%.o,$(ENGINE) $(RISCOS))
SM_RO_OBJS := $(patsubst %.c,$(OUT)/ro/%.o,$(SOFTMIDI))

$(OUT)/ro/third_party/%.o: third_party/%.c | riscos-toolchain-present
	@mkdir -p $(dir $@)
	$(RO_CC) $(RISCOS_CFLAGS) -std=gnu99 $(SM_INC) -c $< -o $@
$(OUT)/ro/%.o: %.c $(HEADERS) | riscos-toolchain-present
	@mkdir -p $(dir $@)
	$(RO_CC) $(RISCOS_CFLAGS) -std=gnu99 -Wall -Wextra $(SM_INC) -c $< -o $@

# riscos-crossdev 1.13 or later: its UnixLib has word-aligned data. With
# 1.12 and earlier, where some of UnixLib's data landed depended on the
# program, and Groove 0.2 to 0.4.2 aborted at start-up on a machine with
# alignment exceptions on. Refuse such a toolchain rather than build that.
UNIXLIB_A := $(RISCOS_TOOLCHAIN)/arm-riscos-gnueabihf/lib/libunixlib.a
$(OUT)/unixlib-aligned: $(UNIXLIB_A) tools/align-libs.py | riscos-toolchain-present
	@mkdir -p $(OUT)
	@python3 tools/align-libs.py --check $(UNIXLIB_A) || { echo "$(UNIXLIB_A): data not word-aligned; use riscos-crossdev 1.13 or later" >&2; exit 1; }
	@touch $@

$(OUT)/groove: $(RO_OBJS) $(SM_RO_OBJS) riscos/handler.s $(OUT)/unixlib-aligned
	$(RO_CC) $(RISCOS_CFLAGS) $(RISCOS_LDFLAGS) -o $@ $(RO_OBJS) $(SM_RO_OBJS) riscos/handler.s -lpthread -lm

# check-all.sh includes check-data-align.py from riscos-crossdev 1.13.
checks: $(OUT)/groove
	$(CHECK_ALL) $(OUT)/groove
	$(CHECK_UNALIGNED) -Iengine -Iriscos $(SM_INC) $(ENGINE) $(RISCOS)

# Strada's sprite maker: 8-bit alpha, 90 and 180 dpi (app/mksprites.py).
$(OUT)/!Sprites,ff9 $(OUT)/!Sprites11,ff9 &: app/groove-1024.png app/mksprites.py
	@mkdir -p $(OUT)
	python3 app/mksprites.py $(OUT)

APPFILES := app/!Run,feb app/!Boot,feb app/!Help,fff
$(OUT)/Groove.zip: $(OUT)/groove $(OUT)/!Sprites,ff9 $(OUT)/!Sprites11,ff9 $(APPFILES) $(wildcard app/Licences/*) docs/guide/index.html $(wildcard docs/guide/images/*.png) | checks
	rm -rf $(OUT)/!Groove && mkdir -p $(OUT)/!Groove
	$(RO_STRIP) -o $(OUT)/groove.stripped $(OUT)/groove
	$(ELF2AIF) -e $(OUT)/groove.stripped $(OUT)/!Groove/!RunImage,ff8 >/dev/null
	cp $(APPFILES) $(OUT)/!Sprites,ff9 $(OUT)/!Sprites11,ff9 $(OUT)/!Groove/
	mkdir -p $(OUT)/!Groove/Licences
	cp app/Licences/*,fff $(OUT)/!Groove/Licences/
	mkdir -p $(OUT)/!Groove/Guide/images
	cp docs/guide/index.html $(OUT)/!Groove/Guide/
	cp docs/guide/images/*.png $(OUT)/!Groove/Guide/images/
	$(ROZIP) $@ -C $(OUT) !Groove
	@echo "$@: unzip it on RISC OS (SparkFS or InfoZip) and run !Groove"

# --- Linux tests --------------------------------------------------------------------
HOSTCC ?= gcc
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
HOST_CFLAGS := -std=gnu99 -O1 -g -Wall -Wextra -Wno-unused-parameter -D_DEFAULT_SOURCE $(SAN)

test: test-engine test-handler test-ui

# The engine: units, a recording round trip, files, a bounce (64-bit).
$(OUT)/test_engine: host/test_engine.c host/engrave_svg.c $(ENGINE) $(HEADERS) $(SOFTMIDI)
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOST_CFLAGS) $(SM_INC) -o $@ host/test_engine.c host/engrave_svg.c $(ENGINE) $(SOFTMIDI) -lpthread -lm
# A score file as the Score window would show it: out/render_score FILE OUT.svg
$(OUT)/render_score: host/render_score.c host/engrave_svg.c $(ENGINE) $(HEADERS) $(SOFTMIDI)
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOST_CFLAGS) $(SM_INC) -o $@ host/render_score.c host/engrave_svg.c $(ENGINE) $(SOFTMIDI) -lpthread -lm
# (the same, optimised and without the sanitisers, for many scores at once)
$(OUT)/render_fast: host/render_score.c host/engrave_svg.c $(ENGINE) $(HEADERS) $(SOFTMIDI)
	@mkdir -p $(OUT)
	$(HOSTCC) -std=gnu99 -O2 -g -D_DEFAULT_SOURCE $(SM_INC) -o $@ host/render_score.c host/engrave_svg.c $(ENGINE) $(SOFTMIDI) -lpthread -lm
# The SoundFont tests use TimGM6mb (GPL-2; for the tests only, never
# shipped), fetched from Ubuntu's package and checked by sha256.
TEST_SF ?= $(OUT)/TimGM6mb.sf2
TIMGM_DEB := http://archive.ubuntu.com/ubuntu/pool/universe/t/timgm6mb-soundfont/timgm6mb-soundfont_1.3-5_all.deb
soundfont: $(OUT)/TimGM6mb.sf2
$(OUT)/TimGM6mb.sf2:
	@mkdir -p $(OUT)/dl
	curl -fsSL -o $(OUT)/dl/timgm.deb $(TIMGM_DEB)
	cd $(OUT)/dl && ar x timgm.deb data.tar.xz && tar xJf data.tar.xz ./usr/share/sounds/sf2/TimGM6mb.sf2
	echo "c5378b62028c920cb11e4803327983fee2f2cdff5dc89c708e39da417e51c854  $(OUT)/dl/usr/share/sounds/sf2/TimGM6mb.sf2" | sha256sum -c --quiet
	mv $(OUT)/dl/usr/share/sounds/sf2/TimGM6mb.sf2 $@ && rm -rf $(OUT)/dl
test-engine: $(OUT)/test_engine $(TEST_SF)
	GROOVE_TEST_SOUNDFONT=$(TEST_SF) $(OUT)/test_engine $(OUT)/test.wav

# The SharedSound handler, as ARM code in Unicorn (needs clang, llvm-objcopy
# and "pip install unicorn").
$(OUT)/%.bin: riscos/%.s
	@mkdir -p $(OUT)
	clang --target=armv7a-none-eabi -c $< -o $(OUT)/$*.o
	llvm-objcopy -O binary --only-section=.text $(OUT)/$*.o $@
$(OUT)/fake_fills.bin: host/fake_fills.s
	@mkdir -p $(OUT)
	clang --target=armv7a-none-eabi -c $< -o $(OUT)/fake_fills.o
	llvm-objcopy -O binary --only-section=.text $(OUT)/fake_fills.o $@
test-handler: $(OUT)/handler.bin $(OUT)/fake_fills.bin
	python3 host/test_handler.py $^

# The Wimp front end against the fake RISC OS: 32-bit, so ints hold
# pointers as on RISC OS (needs gcc-13-multilib).
$(OUT)/test_ui: host/test_ui.c host/fake_ro.c host/fake_ro.h host/fake_font.h $(ENGINE) $(RISCOS) $(HEADERS) $(SOFTMIDI)
	@mkdir -p $(OUT)
	$(HOSTCC) -m32 $(HOST_CFLAGS) $(SM_INC) -Ihost/stubs -Dmain=groove_main -c riscos/main.c -o $(OUT)/ui_main.o
	$(HOSTCC) -m32 $(HOST_CFLAGS) $(SM_INC) -Ihost/stubs -o $@ host/test_ui.c host/fake_ro.c $(OUT)/ui_main.o \
	    $(filter-out riscos/main.c,$(RISCOS)) $(ENGINE) $(SOFTMIDI) -lpthread -lm
test-ui: $(OUT)/test_ui $(TEST_SF)
	GROOVE_TEST_SOUNDFONT=$(TEST_SF) $(OUT)/test_ui
	GROOVE_TEST_SOUNDFONT=$(TEST_SF) GROOVE_TEST_MWC=3 $(OUT)/test_ui

shots: test-ui
	python3 host/shots.py /tmp/groove_shots/*.log $(OUT)/screenshots

demo: $(OUT)/test_engine
	$(OUT)/test_engine $(OUT)/demo.wav

clean:
	rm -rf $(OUT)

.PHONY: soundfont all check checks test test-engine test-handler test-ui shots demo clean
