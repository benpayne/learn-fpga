# Host test of snapshot.c against the real FatFs (ff15) and img_disk.c.
SRC := ../../src
FF  := ../../lib/no-OS-FatFS/FatFs_SPI/ff15/source
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter \
          -Istub -I$(SRC) -I$(FF)

snapshot_test: snapshot_test.c $(SRC)/snapshot.c $(SRC)/snapshot.h $(SRC)/img_disk.c
	$(CC) $(CFLAGS) snapshot_test.c $(SRC)/snapshot.c $(SRC)/img_disk.c \
	    $(FF)/ff.c $(FF)/ffunicode.c $(FF)/ffsystem.c -o $@

run: snapshot_test
	./run.sh

clean:
	rm -f snapshot_test card.bin
.PHONY: run clean
