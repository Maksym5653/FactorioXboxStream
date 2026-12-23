# Makefile for FactorioXboxClient (libxenon / XeLL)
# Requires DEVKITXENON environment variable pointing to libxenon toolchain

ifeq ($(strip $(DEVKITXENON)),)
$(error "Please set DEVKITXENON in your environment (e.g. export DEVKITXENON=/usr/local/xenon)")
endif

include $(DEVKITXENON)/rules

DEPSDIR  := .
LD       := $(CC)
TARGET   := xenon
OBJS     := main.o
CFLAGS   += $(MACHDEP) -O2 -Wall -I$(LIBXENON_INC) -I../../protocol
LIBPATHS := -L$(LIBXENON_LIB) -L$(DEVKITXENON)/xenon/lib/32
LDFLAGS  := $(MACHDEP)
LIBS     := -lxenon -lm

all: $(TARGET).elf32
	cp $(TARGET).elf32 $(TARGET).elf

$(TARGET).elf: $(OBJS)

clean:
	rm -f $(OBJS) *.d $(TARGET).elf $(TARGET).elf32
