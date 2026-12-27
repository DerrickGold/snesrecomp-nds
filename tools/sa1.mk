# Experimental SA-1 smoke build for the expanded 32 MiB layout (arm9/sa1). Run by tools/build_sa1.sh
# from the build folder of a port. Everything is made under build/sa1.
#
# The runtime is compiled twice from one list: once for the console (scheduler, stepper, picture,
# sound processor), and once with SNESRECOMP_GUEST_BUS=1 for the compiled programs. Each compiled
# program is linked with its own copy of that second runtime into one relocatable object in which
# every symbol but its entry is local, so the two processors share no variable.
.PHONY: all
all: build/sa1/game.elf

CC := arm-none-eabi-gcc
CXX := arm-none-eabi-g++
AR := arm-none-eabi-gcc-ar
LD := arm-none-eabi-ld
OBJCOPY := arm-none-eabi-objcopy

S := $(SNESDS_ROOT)
RT := $(SNESDS_RUNTIME)
O := build/sa1
SOURCES := $(shell cat $(S)/runtime-sa1-sources.txt)
ARCH := -mcpu=arm946e-s+nofp
SPECS := -specs=$(S)/arm9/ds_arm9_32mb.specs
INC_RT := -I$(RT)/include -I$(RT)/src -I$(RT)/src/core -I$(RT)/src/runner -I$(RT)/src/snes \
    -I$(RT)/src/support -I$(RT)/src/snes/accuracy/include
INC_DS := -I$(S)/include -I$(S)/arm9 -I$(BLOCKSDS)/libs/libnds/include
# SA1_WINDOW_ENTRIES: entries of the scheduler's record of a window (the runtime's default is
# 1,024, about 115 KB). Every unit that sees the record has to be compiled with the same number.
COMMON := $(ARCH) $(SPECS) -ffunction-sections -fdata-sections -fno-strict-aliasing \
    -DSNESDS_STOCK_RAM=0 -DSNESRECOMP_TRACE=0 -DSNESRECOMP_ENABLE_SIMD=0 \
    $(if $(SA1_WINDOW_ENTRIES),-DSR_SA1_WINDOW_ENTRIES=$(SA1_WINDOW_ENTRIES))
# Speed for everything that a frame runs. Generated code as the shipping ports compile it.
HOT ?= -marm -O2
GENERATED ?= -mthumb -Os
# Each private program exposes only its guest entry point. Neither owns
# an APU nor enables an entry histogram. Keep checks and checkpoint waits.
GUEST := -DSNESRECOMP_GUEST_BUS=1 -DSNESRECOMP_COMPACT_SHIPPING=1 \
    -DSNESRECOMP_ENTRY_MX_HISTORY=0 -DSNESRECOMP_BATCH_APU_POLLS=0
# Sizes of the driver of compiled programs, which is written for a PC (lane.h, follow.h).
# L_VARIANTS: schedules kept per processor, each sized by sizeof(SrSA1BlockTime)
# (sa1_main.c can set another number for a run).
SA1_STACK ?= 131072
# Optional shared physical stack budget. Zero preserves one stack per logical level.
SA1_STACK_SLOTS ?= 0
LANE ?= -DF_STACK=$(SA1_STACK) -DSNESDS_SA1_STACK_SLOTS=$(SA1_STACK_SLOTS) -DF_FIFO=1 -DL_TEMPLATES=16384 -DL_CLAIMS=64 -DL_VARIANTS=512 -DSNESDS_SA1_STACK_MARK=0xA5 \
    -DFOLLOW_STATIC=1 -DFOLLOW_SWITCH=SnesDs_CoroutineSwitch -DFOLLOW_FRESH=SnesDs_CoroutinePrepare \
    -include $(S)/arm9/sa1/sa1_switch.h

# Experimental placement: SA1_ITCM names a file with one function section per line (the name
# behind .text., as the linker map shows it). They run from the 32 KiB of ITCM, which costs no
# cache refill. Applies to the console, its driver of compiled code and the first runtime.
ITCM := $(if $(SA1_ITCM),$(foreach f,$(shell cat $(SA1_ITCM)),--rename-section .text.$(f)=.itcm.$(f)))
PLACE = $(if $(ITCM),$(OBJCOPY) $(ITCM) $@)

# libnds keeps 1.5 KiB of its own data in DTCM. What this leaves of the 4 KiB that the stock
# script reserves goes to the main stack, on which the scheduler and the driver run: 12 KiB.
DTCM_DATA ?= 0x680

# The ARM7 and ARM9 must both expose ordered live-port operations.
ifeq ($(SA1_SOUND),arm7)
SOUND := -DSNESRECOMP_PLATFORM_HOOKS=1 -DSNESRECOMP_LOCAL_APU=0 -DSNESDS_APU_ORDERED=1
SOUND_OBJECTS := $(O)/ds/apu7_link.o
CONSOLE_SOUND := -DSNESDS_SA1_SOUND_BACKEND=1 -DSNESDS_APU_ORDERED=1
else ifneq ($(filter-out arm9,$(SA1_SOUND)),)
$(error SA1_SOUND must be arm9 or arm7)
endif

# SA1_VIDEO=hw: the picture through the DS video hardware (video_hw.c) and no software line
# renderer in the first runtime.
VIDEO_OBJECT := $(O)/ds/video.o
ifeq ($(SA1_VIDEO),hw)
VIDEO := -DSNESRECOMP_PLATFORM_HOOKS=1 -DSNESRECOMP_PPU_HARDWARE_ONLY=1
VIDEO_OBJECT := $(O)/ds/video_hw.o
CONSOLE_VIDEO := -DSNESDS_SA1_VIDEO_HOOK=1
endif

# The emulator can time and inspect completed frames itself in a play build.
ifeq ($(SA1_PLAY),1)
ifneq ($(SA1_VIDEO),hw)
$(error SA1_PLAY=1 requires SA1_VIDEO=hw)
endif
CONSOLE_VIDEO += -DSNESDS_SA1_PLAY=1
# The expanded player keeps ARM7 sample storage in RAM. Bank D can
# hold the 4bpp layers until the display takes the new maps and OAM.
VIDEO_STAGE := -DSNESDS_VIDEO_BG_STAGE_D=1
endif
HOOKS := $(sort $(SOUND) $(VIDEO))

HOST_OBJECTS := $(addprefix $(O)/rt/,$(patsubst %.cpp,%.o,$(SOURCES:.c=.o)))
GUEST_OBJECTS := $(addprefix $(O)/rtg/,$(patsubst %.cpp,%.o,$(SOURCES:.c=.o)))
PORT_SOURCES := $(wildcard $(SA1_PORT)/*.c) $(wildcard $(SA1_PORT)/*.S)
PORT_OBJECTS := $(addprefix $(O)/port/,$(addsuffix .o,$(basename $(notdir $(PORT_SOURCES)))))
LAYER_OBJECTS = $(O)/ds/sa1_console.o $(O)/ds/sa1_main.o $(VIDEO_OBJECT) $(O)/ds/coroutine.o \
    $(O)/ds/coroutine_stack.o $(O)/ds/runtime_shims.o $(O)/ds/tables.o
PROGRAMS := $(if $(SA1_PROGRAMS),main sa1)
PROGRAM_OBJECTS := $(addprefix $(O)/program_,$(addsuffix .o,$(PROGRAMS)))
PORT_DEFS := $(SA1_PORT_DEFS) $(if $(SA1_PROGRAMS),-DSA1TEST_COMPILED=1)

$(O)/rt/%.o: $(RT)/%.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) $(HOT) -std=gnu11 -DNDEBUG $(HOOKS) $(INC_RT) -w -c $< -o $@
	@$(PLACE)
$(O)/rt/%.o: $(RT)/%.cpp
	@mkdir -p $(@D)
	@$(CXX) $(COMMON) $(HOT) -std=gnu++20 -fno-exceptions -fno-rtti -DNDEBUG $(HOOKS) $(INC_RT) -w -c $< -o $@
$(O)/rtg/%.o: $(RT)/%.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) $(HOT) -std=gnu11 -DNDEBUG $(GUEST) $(INC_RT) -w -c $< -o $@
$(O)/rtg/%.o: $(RT)/%.cpp
	@mkdir -p $(@D)
	@$(CXX) $(COMMON) $(HOT) -std=gnu++20 -fno-exceptions -fno-rtti -DNDEBUG $(GUEST) $(INC_RT) -w -c $< -o $@
$(O)/libhost.a: $(HOST_OBJECTS)
	@rm -f $@ && $(AR) rcs $@ $^
$(O)/libguest.a: $(GUEST_OBJECTS)
	@rm -f $@ && $(AR) rcs $@ $^

# One compiled program: SA1_PROGRAMS/<name> holds its generated C.
define program
$(1)_SOURCES := $$(sort $$(wildcard $(SA1_PROGRAMS)/$(1)/*.c))
$(1)_OBJECTS := $$(addprefix $(O)/gen/$(1)/,$$(notdir $$($(1)_SOURCES:.c=.o)))
$(O)/gen/$(1)/%.o: $(SA1_PROGRAMS)/$(1)/%.c
	@mkdir -p $$(@D)
	@$(CC) $(COMMON) $(GENERATED) -std=gnu11 $(GUEST) -I$(SA1_PROGRAMS)/$(1) $(INC_RT) -w -c $$< -o $$@
$(O)/gen/$(1)/guest_api.o: $(SA1_NATIVE)/guest.c
	@mkdir -p $$(@D)
	@$(CC) $(COMMON) $(HOT) -std=gnu11 $(GUEST) -Dguest_api=guest_api_$(1) -DGUEST_PROMOTED=false \
	    $(if $(wildcard $(SA1_PROGRAMS)/$(1)/guest_space_v2.c),-DGUEST_SPACE=1) \
	    $(if $(wildcard $(SA1_PROGRAMS)/$(1)/block_clocks_v2.c),-DGUEST_BLOCK_CLOCKS=1) -I$(SA1_PROGRAMS)/$(1) $(INC_RT) -I$(SA1_NATIVE) -w -c $$< -o $$@
$(O)/program_$(1).o: $$($(1)_OBJECTS) $(O)/gen/$(1)/guest_api.o $(O)/libguest.a
	@$(LD) -r -o $$@.all.o $$($(1)_OBJECTS) $(O)/gen/$(1)/guest_api.o $(O)/libguest.a
	@$(OBJCOPY) --keep-global-symbol=guest_api_$(1) $$@.all.o $$@
	@rm -f $$@.all.o
endef
$(foreach p,$(PROGRAMS),$(eval $(call program,$(p))))

$(O)/ds/sa1_console.o: $(S)/arm9/sa1/sa1_console.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) $(HOT) -std=gnu11 -Wall -Wno-unused-function -Wno-unused-parameter -DSNESDS_SA1_LANES=1 -DSNESRECOMP_GUEST_BUS=1 \
	    -DSNESDS_SA1_NOW=SnesDs_SA1Now $(LANE) $(HOOKS) $(CONSOLE_SOUND) $(CONSOLE_VIDEO) $(INC_RT) $(INC_DS) -I$(SA1_NATIVE) -c $< -o $@
	@$(PLACE)
$(O)/ds/sa1_main.o: $(S)/arm9/sa1/sa1_main.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) -mthumb -Os -std=gnu11 -Wall $(CONSOLE_SOUND) $(CONSOLE_VIDEO) $(INC_RT) $(INC_DS) -c $< -o $@
$(O)/ds/apu7_link.o: $(S)/arm9/apu7_link.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) $(HOT) -std=gnu11 -Wall -Wno-unused-parameter $(HOOKS) $(INC_RT) $(INC_DS) -c $< -o $@
$(O)/ds/video.o: $(S)/arm9/video.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) $(HOT) -std=gnu11 -Wall -DSNESDS_VIDEO_SW=1 $(INC_DS) -c $< -o $@
$(O)/ds/runtime_shims.o: $(S)/arm9/runtime_shims.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) $(HOT) -std=gnu11 -Wall $(INC_DS) -c $< -o $@
$(O)/ds/video_hw.o: $(S)/arm9/video_hw.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) $(HOT) -std=gnu23 -Wall -Wno-unused-parameter $(HOOKS) $(VIDEO_STAGE) $(INC_RT) $(INC_DS) -c $< -o $@
$(O)/ds/coroutine.o: $(S)/arm9/coroutine.S
	@mkdir -p $(@D)
	@$(CC) $(ARCH) -c $< -o $@
$(O)/ds/coroutine_stack.o: $(S)/arm9/sa1/sa1_switch.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) -mthumb -Os -std=gnu11 -Wall $(INC_DS) -c $< -o $@
$(O)/ds/tables.o: $(SA1_TABLES)
	@mkdir -p $(@D)
	@$(CC) $(COMMON) -mthumb -Os -std=gnu11 $(INC_RT) -w -c $< -o $@
$(O)/port/%.o: $(SA1_PORT)/%.c
	@mkdir -p $(@D)
	@$(CC) $(COMMON) -mthumb -Os -std=gnu11 -Wall $(PORT_DEFS) $(INC_RT) $(INC_DS) -c $< -o $@
$(O)/port/%.o: $(SA1_PORT)/%.S
	@mkdir -p $(@D)
	@$(CC) $(ARCH) $(PORT_DEFS) -DSNESDS_SA1_IMAGE='"$(SA1_IMAGE)"' -c $< -o $@

$(O)/game.elf: $(LAYER_OBJECTS) $(SOUND_OBJECTS) $(PORT_OBJECTS) $(PROGRAM_OBJECTS) $(O)/libhost.a
	@$(CC) $(ARCH) -mthumb $(SPECS) $(LAYER_OBJECTS) $(SOUND_OBJECTS) $(PORT_OBJECTS) $(PROGRAM_OBJECTS) -L$(BLOCKSDS)/libs/libnds/lib \
	    -Wl,--start-group $(O)/libhost.a -lnds9 -lstdc++ -lsupc++ -lc -Wl,--end-group \
	    -Wl,--gc-sections -Wl,--wrap=exit,--wrap=abort -Wl,--defsym=__dtcm_data_size=$(DTCM_DATA) -Wl,-Map,$(O)/game.map -o $@
	@arm-none-eabi-size $@
