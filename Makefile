ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

include $(DEVKITPRO)/wut/share/wut_rules

TARGET         := SDL4_project
BUILD          := build
SOURCES        := source
INCLUDES       := include

APP_NAME       := SDL4 project
APP_SHORTNAME  := SDL4 project
APP_AUTHOR     := @abbie_1874 and the BP OS official corporation on discord
APP_ICON       := $(CURDIR)/assets/icon.png

CFLAGS         := -O3 -ffast-math -Wall $(MACHDEP) $(INCLUDE)
CXXFLAGS       := $(CFLAGS) -std=gnu++17
ASFLAGS        := -g $(MACHDEP)
LDFLAGS        := -g $(MACHDEP) $(RPXSPECS) -Wl,-Map,$(notdir $*.map)
export LD      := $(CXX)

LIBS           := -lavformat -lavcodec -lswresample -lavutil -lSDL2_ttf -lSDL2 -lfreetype -lbrotlidec -lbrotlicommon -lharfbuzz -lbz2 -lpng16 -lz -lm -lwut
LIBDIRS        := $(PORTLIBS) $(WUT_ROOT)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)
export VPATH    := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR  := $(CURDIR)/$(BUILD)

CFILES         := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES       := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
export OFILES  := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o)

export INCLUDE := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                  $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                  -I$(CURDIR)/$(BUILD)

export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: $(BUILD) clean all

all: $(BUILD)
	$(MAKE) -C $(BUILD) -f $(CURDIR)/Makefile

$(BUILD):
	@[ -d $@ ] || mkdir -p $@

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).elf $(TARGET).rpx $(TARGET).wuhb

else

DEPENDS := $(OFILES:.o=.d)

all: $(OUTPUT).rpx $(OUTPUT).wuhb

$(OUTPUT).elf: $(OFILES)

-include $(DEPENDS)

endif
