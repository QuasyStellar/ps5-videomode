ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined)
endif

ELF := videomode.elf
CFLAGS := -std=c11 -Wall -Wextra -Werror -O2 -g -Wl,--build-id=none

all: $(ELF)

$(ELF): main.c fixes.c web.c ../avweb/webcore.c ../avweb/page.c ../avsel/avseld.c ../avsel/patches.c ../avsel/avsel.c ../avsel/edid.c ../avsel/edid.h
	$(CC) $(CFLAGS) -I../avsel -o $@ main.c fixes.c web.c ../avweb/webcore.c ../avweb/page.c ../avsel/edid.c -lSceRegMgr -lSceVideoOut -lSceAppInstUtil -lSceUserService -lSceSystemService -lSceIpmi -lpthread

clean:
	rm -f $(ELF)

.PHONY: all clean
