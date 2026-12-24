#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITARM)/3ds_rules

#---------------------------------------------------------------------------------
# STREDS - a 3DS app for movies, series and videos
#
#   make          STREDS.3dsx (the Homebrew Launcher)
#   make cia      STREDS.cia  (installed; needs makerom and bannertool, see BUILDING.md)
#---------------------------------------------------------------------------------
TARGET		:=	STREDS
BUILD		:=	build
CIA_BUILD	:=	build_cia
SOURCES		:=	source source/kb source/mobiclip
DATA		:=	data
INCLUDES	:=	include source
ROMFS		:=	romfs
GRAPHICS	:=	gfx brand/streds/gfx
GFXBUILD	:=	$(BUILD)
CIA_ELF		:=	$(CIA_BUILD)/$(TARGET)

APP_TITLE		:=	STREDS
APP_DESCRIPTION	:=	Movies, series and videos
APP_AUTHOR		:=	Jeeoo
ICON			:=	brand/streds/icon.png
BANNER_DIR		:=	brand/streds
APP_PRODUCT		:=	CTR-H-STRD
APP_UNIQUE_ID	:=	0xF5E3D

#---------------------------------------------------------------------------------
# options for code generation
#---------------------------------------------------------------------------------
ARCH	:=	-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft

CFLAGS	:=	-g -Wall -O2 -mword-relocations \
			-ffunction-sections \
			$(ARCH)

CFLAGS	+=	$(INCLUDE) -D__3DS__
# File names in the finished app (assert messages) without this computer's folders
CFLAGS	+=	-ffile-prefix-map=$(or $(shell cygpath -m "$(TOPDIR)" 2>/dev/null),$(TOPDIR))/=

# The installed build (make cia).
ifeq ($(CIA),1)
CFLAGS	+=	-DAPP_CIA
endif

CXXFLAGS	:= $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++20

ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map) -Wl,--section-ordering-file=$(TOPDIR)/third_party/h264_order.ld -Wl,--wrap=pthread_create,--wrap=pthread_join,--wrap=pthread_detach

LIBS	:= -lcitro2d -lcitro3d -lavformat -lavcodec -lavutil -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz -lctru -lm

#---------------------------------------------------------------------------------
# list of directories containing libraries, this must be the top level containing
# include and lib
#---------------------------------------------------------------------------------
LIBDIRS	:= $(CTRULIB) $(PORTLIBS) $(TOPDIR)/third_party/ffmpeg


#---------------------------------------------------------------------------------
# no real need to edit anything past this point unless you need to add additional
# rules for different file extensions
#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(BUILD)/$(TARGET)
export TOPDIR	:=	$(CURDIR)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
			$(foreach dir,$(GRAPHICS),$(CURDIR)/$(dir)) \
			$(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
PICAFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.v.pica)))
SHLISTFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.shlist)))
GFXFILES	:=	$(foreach dir,$(GRAPHICS),$(notdir $(wildcard $(dir)/*.t3s)))
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

#---------------------------------------------------------------------------------
# use CXX for linking C++ projects, CC for standard C
#---------------------------------------------------------------------------------
ifeq ($(strip $(CPPFILES)),)
	export LD	:=	$(CC)
else
	export LD	:=	$(CXX)
endif

#---------------------------------------------------------------------------------
ifeq ($(GFXBUILD),$(BUILD))
export T3XFILES :=  $(GFXFILES:.t3s=.t3x)
else
export ROMFS_T3XFILES	:=	$(patsubst %.t3s, $(GFXBUILD)/%.t3x, $(GFXFILES))
export T3XHFILES		:=	$(patsubst %.t3s, $(BUILD)/%.h, $(GFXFILES))
endif
#---------------------------------------------------------------------------------

export OFILES_SOURCES 	:=	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)

export OFILES_BIN	:=	$(addsuffix .o,$(BINFILES)) \
			$(PICAFILES:.v.pica=.shbin.o) $(SHLISTFILES:.shlist=.shbin.o) \
			$(addsuffix .o,$(T3XFILES))

export OFILES := $(OFILES_BIN) $(OFILES_SOURCES)

export HFILES	:=	$(PICAFILES:.v.pica=_shbin.h) $(SHLISTFILES:.shlist=_shbin.h) \
			$(addsuffix .h,$(subst .,_,$(BINFILES))) \
			$(GFXFILES:.t3s=.h)

export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

export _3DSXDEPS	:=	$(if $(NO_SMDH),,$(OUTPUT).smdh)

ifeq ($(strip $(ICON)),)
	icons := $(wildcard *.png)
	ifneq (,$(findstring $(TARGET).png,$(icons)))
		export APP_ICON := $(TOPDIR)/$(TARGET).png
	else
		ifneq (,$(findstring icon.png,$(icons)))
			export APP_ICON := $(TOPDIR)/icon.png
		endif
	endif
else
	export APP_ICON := $(TOPDIR)/$(ICON)
endif

ifeq ($(strip $(NO_SMDH)),)
	export _3DSXFLAGS += --smdh=$(OUTPUT).smdh
endif

ifneq ($(ROMFS),)
	export _3DSXFLAGS += --romfs=$(CURDIR)/$(ROMFS)
endif

.PHONY: all clean cia
.DEFAULT_GOAL := all

#---------------------------------------------------------------------------------
# The installable .cia (see BUILDING.md). Built apart (build_cia/) so the .3dsx build stays as it is.
#---------------------------------------------------------------------------------
cia: export PATH := $(TOPDIR)/tools/cia:$(PATH)
cia:
	@command -v makerom >/dev/null 2>&1 || { echo "makerom not found (see BUILDING.md)"; exit 1; }
	@command -v bannertool >/dev/null 2>&1 || { echo "bannertool not found (see BUILDING.md)"; exit 1; }
	@$(MAKE) --no-print-directory CIA=1 BUILD=$(CIA_BUILD)
	@# (a .cia starts at the first byte of the program: third_party/h264_order.ld put other code there once)
	@arm-none-eabi-nm $(CIA_ELF).elf | grep -qi "^00100000 t _start$$" || { echo "the program's start is not at its beginning: this .cia would crash"; exit 1; }
	@bannertool makebanner -ci $(BANNER_DIR)/banner.cgfx -a cia/banner.wav -o $(CIA_BUILD)/banner.bnr
	@bannertool makesmdh -s "$(APP_TITLE)" -l "$(APP_DESCRIPTION)" -p "$(APP_AUTHOR)" -i $(ICON) -o $(CIA_BUILD)/icon.smdh
	@makerom -f cia -o $(TARGET).cia -elf $(CIA_ELF).elf -rsf cia/app.rsf -icon $(CIA_BUILD)/icon.smdh \
		-banner $(CIA_BUILD)/banner.bnr -exefslogo -target t -ver 144 -DAPP_ROMFS=$(ROMFS) \
		-DAPP_TITLE="$(APP_TITLE)" -DAPP_PRODUCT=$(APP_PRODUCT) -DAPP_UNIQUE_ID=$(APP_UNIQUE_ID)
	@echo built ... $(TARGET).cia

#---------------------------------------------------------------------------------
all: $(BUILD) $(GFXBUILD) $(DEPSDIR) $(ROMFS_T3XFILES) $(T3XHFILES)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile $(if $(CIA),$(OUTPUT).elf)
	@$(if $(CIA),true,cp -p $(OUTPUT).3dsx $(TARGET).3dsx)

$(BUILD):
	@mkdir -p $@

ifneq ($(GFXBUILD),$(BUILD))
$(GFXBUILD):
	@mkdir -p $@
endif

ifneq ($(DEPSDIR),$(BUILD))
$(DEPSDIR):
	@mkdir -p $@
endif

#---------------------------------------------------------------------------------
clean:
	@echo clean ...
	@rm -fr build build_cia $(TARGET)* $(GFXBUILD)

#---------------------------------------------------------------------------------
$(GFXBUILD)/%.t3x	$(BUILD)/%.h	:	%.t3s
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	@tex3ds -i $< -H $(BUILD)/$*.h -d $(DEPSDIR)/$*.d -o $(GFXBUILD)/$*.t3x

#---------------------------------------------------------------------------------
else

#---------------------------------------------------------------------------------
# main targets
#---------------------------------------------------------------------------------
$(OUTPUT).3dsx	:	$(OUTPUT).elf $(_3DSXDEPS)

$(OFILES_SOURCES) : $(HFILES)

$(OUTPUT).elf	:	$(OFILES)

# The build's date (the log's "started from" line): made again whenever anything else was.
builddate.o	:	$(filter-out builddate.o,$(OFILES))

# The Old 3DS MobiClip decoder (source/mobiclip, see its README): Clownsec's configuration, and FFmpeg's
# internal bit-reader headers from the FFmpeg source third_party/build_ffmpeg.sh unpacks.
MOBI_FFSRC := $(TOPDIR)/third_party/src/ffmpeg-7.1
mobiclip.o mobicompat.o mobidec.o : CFLAGS := -I$(MOBI_FFSRC) -I$(MOBI_FFSRC)/libavcodec $(CFLAGS) -O3 -w -DMOBI_OPT_CONST=0x08bbda5e

#---------------------------------------------------------------------------------
%.bin.o	%_bin.h :	%.bin
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	@$(bin2o)

#---------------------------------------------------------------------------------
.PRECIOUS	:	%.t3x %.shbin
#---------------------------------------------------------------------------------
%.t3x.o	%_t3x.h :	%.t3x
#---------------------------------------------------------------------------------
	$(SILENTMSG) $(notdir $<)
	$(bin2o)

#---------------------------------------------------------------------------------
%.shbin.o %_shbin.h : %.shbin
#---------------------------------------------------------------------------------
	$(SILENTMSG) $(notdir $<)
	$(bin2o)

-include $(DEPSDIR)/*.d

#---------------------------------------------------------------------------------------
endif
#---------------------------------------------------------------------------------------
