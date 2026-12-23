# Makefile for FactorioXboxClient (libxenon / XeLL)
# Requires DEVKITXENON environment variable pointing to libxenon toolchain

ifeq ($(strip $(DEVKITXENON)),)
$(error "Please set DEVKITXENON in your environment (e.g. export DEVKITXENON=/usr/local/xenon)")
endif

include $(DEVKITXENON)/rules

TARGET   := xenon
OBJS     := main.o
CFLAGS   += -O2 -Wall -I../../protocol
LIBS     := -lxenon -lm

all: $(TARGET).elf

$(TARGET).elf: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

clean:
	rm -f $(OBJS) $(TARGET).elf
