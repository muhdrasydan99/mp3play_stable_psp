TARGET = mp3play_stable
OBJS = main.o

BUILD_PRX = 1
PSP_FW_VERSION = 660

USE_KERNEL_LIBC = 1
USE_KERNEL_LIBS = 1

INCDIR =
CFLAGS = -O2 -G0 -Wall -fno-pic -fno-builtin-printf
CXXFLAGS = $(CFLAGS)
ASFLAGS = $(CFLAGS)

LIBDIR =
LDFLAGS = -nostartfiles
LIBS = -lpspaudio -lpsppower

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build_prx.mak
