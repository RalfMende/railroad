BINS := z21emu read-cs2-config_web getcs2ip

BIN = $@

Z21EMU_OBJS = net.o cs2_net.o loco-state.o config-db.o loco-address.o measurement.o read-cs2-config.o z21-clients.o utils.o xpn_tty.o z21-app-config-sync.o can-tx.o z21emu.o

all: $(BINS)

CFLAGS+=-Wall -pedantic -std=gnu99 -g

read-cs2-config_web: geturl.o loco-state.o config-db.o loco-address.o read-cs2-config.o read-cs2-config_web.o
	$(CC) $(CFLAGS) -o $@ $^ -lcurl -lsqlite3

getcs2ip: cs2_net.o net.o utils.o getcs2ip.o
	$(CC) $(CFLAGS) -o getcs2ip cs2_net.o net.o utils.o getcs2ip.o

z21emu: ${Z21EMU_OBJS}
	$(CC) $(CFLAGS) -o z21emu ${Z21EMU_OBJS} -lpthread -lsqlite3 -luuid

test-loco-state: ../tests/test-loco-state.c read-cs2-config.o loco-state.o config-db.o loco-address.o
	$(CC) $(CFLAGS) -I. -o $@ $^ -lsqlite3

check-loco-state: test-loco-state
	./test-loco-state

test-config-db: ../tests/test-config-db.c read-cs2-config.o loco-state.o config-db.o loco-address.o
	$(CC) $(CFLAGS) -I. -o $@ $^ -lsqlite3

check-config-db: test-config-db
	./test-config-db

test-can-tx: ../tests/test-can-tx.c can-tx.c
	$(CC) $(CFLAGS) -I. -o $@ $^ -lpthread -Wl,--wrap=send

check-can-tx: test-can-tx
	./test-can-tx

check-turnout-protocol: z21emu
	python3 ../tests/test-turnout-protocol.py

check-config-sync: z21emu
	python3 ../tests/test-config-sync.py

.PHONY: all clean check-loco-state check-config-db check-can-tx check-turnout-protocol check-config-sync

clean:
	$(RM) *.o $(BINS) test-loco-state test-config-db test-can-tx
