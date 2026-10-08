# Host-side unit tests for ESP-IDF-independent modules. Usage: make -C tests/host
CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -Werror -O1 -g
SRC_DIR := ../../src
INCLUDES := -I$(SRC_DIR) -Istubs

TESTS := test_config_migrate test_lora_params test_link test_transport

all: run

test_config_migrate: test_config_migrate.c $(SRC_DIR)/app/config_migrate.c $(SRC_DIR)/app/config_migrate.h $(SRC_DIR)/app/config_layouts.h $(SRC_DIR)/app/config.h
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(INCLUDES) -o $@ test_config_migrate.c $(SRC_DIR)/app/config_migrate.c

test_lora_params: test_lora_params.c $(SRC_DIR)/radio/lora_params.c $(SRC_DIR)/radio/lora_params.h
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(INCLUDES) -o $@ test_lora_params.c $(SRC_DIR)/radio/lora_params.c

test_link: test_link.c $(SRC_DIR)/link/frame.c $(SRC_DIR)/link/frame.h $(SRC_DIR)/radio/duty.c $(SRC_DIR)/radio/duty.h
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(INCLUDES) -o $@ test_link.c $(SRC_DIR)/link/frame.c $(SRC_DIR)/radio/duty.c

test_transport: test_transport.c $(SRC_DIR)/link/arq.c $(SRC_DIR)/link/arq.h $(SRC_DIR)/link/reasm.c $(SRC_DIR)/link/reasm.h
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(INCLUDES) -o $@ test_transport.c $(SRC_DIR)/link/arq.c $(SRC_DIR)/link/reasm.c

run: $(TESTS)
	@set -e; for t in $(TESTS); do echo "== $$t"; ./$$t; done

clean:
	rm -f $(TESTS)

.PHONY: all run clean
