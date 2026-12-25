# Host tests of the update code and of the reports: make -C test

CC ?= cc
CFLAGS = -std=c11 -O1 -g -Wall -Wextra -DUPD_HOST_TEST -I. -Istubs -I..
BUILD = build

all: test

$(BUILD)/test_update: test_update.c fake_flash.c fake_flash.h ../uart_update.c ../uart_update.h ../update_image.c ../update_image.h ../flash_store.c
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_update.c fake_flash.c ../update_image.c ../flash_store.c

$(BUILD)/upd_sim: upd_sim.c fake_flash.c fake_flash.h ../stats.c ../stats.h ../uart_update.c ../uart_update.h ../update_image.c ../update_image.h
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -D_POSIX_C_SOURCE=200809L -o $@ upd_sim.c fake_flash.c ../stats.c ../uart_update.c ../update_image.c

$(BUILD)/test_stats: test_stats.c fake_flash.c fake_flash.h ../sampler.c ../sampler.h ../stats.c ../stats.h ../uart_update.c ../uart_update.h ../update_image.c ../update_image.h ../flash_store.c
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_stats.c fake_flash.c ../sampler.c ../uart_update.c ../update_image.c ../flash_store.c

test: $(BUILD)/test_update $(BUILD)/test_stats $(BUILD)/upd_sim
	$(BUILD)/test_update
	$(BUILD)/test_stats
	$(BUILD)/test_stats budget
	python3 test_tools.py $(BUILD)

clean:
	rm -f build/test_update build/test_stats build/upd_sim

.PHONY: all test clean
