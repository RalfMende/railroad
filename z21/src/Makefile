BINS := z21emu read-cs2-config_web getcs2ip

BIN = $@

Z21EMU_OBJS = net.o cs2_net.o cs2-data-functions.o loco-state.o measurement.o read-cs2-config.o subscribe.o utils.o xpn_tty.o geturl.o cs2toz21.o z21emu.o

all: $(BINS)

CFLAGS+=-Wall -pedantic -std=gnu99 -g

read-cs2-config_web: geturl.o loco-state.o read-cs2-config.o read-cs2-config_web.o
	$(CC) $(CFLAGS) -o read-cs2-config_web geturl.o loco-state.o read-cs2-config.o read-cs2-config_web.o -lcurl

getcs2ip: cs2_net.o net.o utils.o getcs2ip.o
	$(CC) $(CFLAGS) -o getcs2ip cs2_net.o net.o utils.o getcs2ip.o

z21emu: ${Z21EMU_OBJS}
	$(CC) $(CFLAGS) -o z21emu ${Z21EMU_OBJS} -lpthread -lsqlite3 -lcurl -luuid

test-loco-state: ../test/test_loco_state.c read-cs2-config.o loco-state.o cs2-data-functions.o
	$(CC) $(CFLAGS) -I. -o $@ $^

check-loco-state: test-loco-state
	./test-loco-state

.PHONY: all clean check-loco-state

clean:
	$(RM) *.o $(BINS) test-loco-state
