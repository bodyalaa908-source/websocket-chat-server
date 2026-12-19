# OPTIONAL: build + run the server/tests on Linux or WSL with sanitizers.
#   make            -> plain build
#   make SAN=address  (or thread, undefined)  -> sanitizer build
# Output goes to build-linux-$(SAN)/
SAN     ?= none
ROOT    := ../..
OUT     := $(ROOT)/build-linux-$(SAN)
SRC     := $(filter-out $(ROOT)/src/main.c,$(wildcard $(ROOT)/src/*.c))
CFLAGS  := -std=gnu11 -g -O1 -D_WIN32 -D_GNU_SOURCE -I. -I$(ROOT)/src -Wall -Wextra -Wno-unused-parameter
ifneq ($(SAN),none)
CFLAGS  += -fsanitize=$(SAN) -fno-omit-frame-pointer
endif
LDFLAGS := -pthread

all: $(OUT)/wschat_server $(OUT)/test_unit

$(OUT):
	mkdir -p $(OUT)
$(OUT)/wschat_server: $(SRC) $(ROOT)/src/main.c shim.c | $(OUT)
	gcc $(CFLAGS) $^ -o $@ $(LDFLAGS)
$(OUT)/test_unit: $(SRC) $(ROOT)/tests/test_unit.c shim.c | $(OUT)
	gcc $(CFLAGS) $^ -o $@ $(LDFLAGS)
