CC ?= cc
PROG ?= iot-claw
MBEDTLS_CFLAGS ?= $(shell pkg-config --cflags mbedtls mbedx509 mbedcrypto 2>/dev/null)
MBEDTLS_LIBS ?= $(shell pkg-config --libs mbedtls mbedx509 mbedcrypto 2>/dev/null || echo -lmbedtls -lmbedx509 -lmbedcrypto)
CPPFLAGS ?= -I. -DMG_TLS=MG_TLS_MBED -DMG_MAX_RECV_SIZE=8388608 -D_GNU_SOURCE $(MBEDTLS_CFLAGS)
CFLAGS ?= -std=gnu11 -O2 -g -Wall -Wextra -Werror
LDLIBS ?= -llua -lpthread -lm $(MBEDTLS_LIBS)

BUILD_DIR := build

LIB_SRCS = config.c secret.c utils/fs_util.c utils/cJSON.c utils/mongoose.c utils/http_client.c provider/provider.c provider/openai.c extension/memory.c extension/skills.c extension/shell.c extension/lua_tool.c extension/tools.c extension/tool_worker.c
APP_SRCS = main.c claw.c agent.c channel/channel.c channel/tui.c channel/wechat.c channel/mqtt.c

LIB_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(LIB_SRCS))
APP_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(APP_SRCS))
DEPS := $(LIB_OBJS:.o=.d) $(APP_OBJS:.o=.d)
TEST_SRCS := $(wildcard tests/test_*.c)
TEST_BINS := $(patsubst tests/%.c,$(BUILD_DIR)/%,$(TEST_SRCS))

ifeq ($(strip $(APP_SRCS)),)
all: $(LIB_OBJS)
else
all: $(PROG)
endif

$(PROG): $(APP_OBJS) $(LIB_OBJS)
	$(CC) $(APP_OBJS) $(LIB_OBJS) $(LDLIBS) -o $@

$(BUILD_DIR)/utils/cJSON.o: utils/cJSON.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -std=gnu11 -O2 -g -c $< -o $@

$(BUILD_DIR)/utils/mongoose.o: utils/mongoose.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -std=gnu11 -O2 -g -c $< -o $@

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(DEPS)

$(BUILD_DIR)/test_%: tests/test_%.c $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB_OBJS) $(LDLIBS) -o $@

test-unit: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "RUN $$t"; $$t; done

ifneq ($(wildcard tests/test_integration.py),)
test-integration: $(PROG)
	python3 tests/test_integration.py ./$(PROG)
test: test-unit test-integration
else
test: test-unit
endif

clean:
	rm -rf $(BUILD_DIR) $(PROG)
