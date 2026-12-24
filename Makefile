TARGET = mp3play_stable
OBJS = main.o audio_driver.o

PSPDEV ?= /pspdev
PSPSDK := $(shell psp-config --pspsdk-path)

INCDIR = . $(PSPDEV)/psp/include $(PSPSDK)/include
LIBDIR = . $(PSPDEV)/psp/lib $(PSPSDK)/lib

CC = psp-gcc
CFLAGS = -O2 -G0 -Wall -fno-pic -fno-builtin-printf -pipe -D_PSP_FW_VERSION=660 $(addprefix -I,$(INCDIR))
LDFLAGS = -q $(addprefix -L,$(LIBDIR)) -T$(PSPSDK)/lib/linkfile.prx -zmax-page-size=128
LIBS = -lpspaudio_driver -lpsppower_driver -lpspdebug -lpspdisplay_driver -lpspctrl_driver -lpspmodinfo -lpspsdk -lpspkernel

all: $(TARGET).prx

main.o: main.c
	$(CC) $(CFLAGS) -c $< -o $@

audio_driver.o: audio_driver.S
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET).elf: $(OBJS)
	psp-ld $(LDFLAGS) $(OBJS) $(LIBS) -o $@
	psp-fixup-imports $@

%.prx: %.elf
	psp-prxgen $< $@

clean:
	rm -f $(TARGET).prx $(TARGET).elf $(OBJS)

.PHONY: all clean