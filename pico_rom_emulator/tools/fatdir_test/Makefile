SRC_DIR := ../../src
CFLAGS  := -std=c11 -O1 -g -Wall -Wextra -Werror -I$(SRC_DIR)

fatdir_test: fatdir_test.c $(SRC_DIR)/fatdir.c $(SRC_DIR)/fatdir.h
	$(CC) $(CFLAGS) fatdir_test.c $(SRC_DIR)/fatdir.c -o $@

clean:
	rm -f fatdir_test

.PHONY: clean
