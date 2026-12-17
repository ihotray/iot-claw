CC ?= cc
PROG ?= iot-claw
DEBUG ?= 0
LTO ?= 0
MBEDTLS_CFLAGS ?= $(shell pkg-config --cflags mbedtls mbedx509 mbedcrypto 2>/dev/null)
MBEDTLS_LIBS ?= $(shell pkg-config --libs mbedtls mbedx509 mbedcrypto 2>/dev/null || echo -lmbedtls -lmbedx509 -lmbedcrypto)
LUA_CFLAGS ?= $(shell pkg-config --cflags lua5.1 2>/dev/null || pkg-config --cflags lua-5.1 2>/dev/null || echo -I/usr/include/lua5.1)
LUA_LIBS ?= $(shell pkg-config --libs lua5.1 2>/dev/null || pkg-config --libs lua-5.1 2>/dev/null || echo -llua5.1)
CPPFLAGS ?= -I. -DMG_TLS=MG_TLS_MBED -DMG_MAX_RECV_SIZE=8388608 -DMG_ENABLE_POSIX_FS=0 -DMG_ENABLE_SSI=0 -DMG_ENABLE_DIRECTORY_LISTING=0 -D_GNU_SOURCE $(MBEDTLS_CFLAGS) $(LUA_CFLAGS)

SIZE_CFLAGS := -Os -ffunction-sections -fdata-sections -fvisibility=hidden
SIZE_LDFLAGS := -Wl,--gc-sections
ifeq ($(DEBUG),1)
OPT_CFLAGS ?= -O2 -g
STRIP_LDFLAGS :=
else
OPT_CFLAGS ?= $(SIZE_CFLAGS)
STRIP_LDFLAGS := -s
endif
ifeq ($(LTO),1)
OPT_CFLAGS += -flto
SIZE_LDFLAGS += -flto
endif

CFLAGS ?= -std=gnu11 $(OPT_CFLAGS) -Wall -Wextra -Werror
VENDOR_CFLAGS := -std=gnu11 $(OPT_CFLAGS)
LDFLAGS ?= $(SIZE_LDFLAGS) $(STRIP_LDFLAGS)
LDLIBS ?= $(LUA_LIBS) -lpthread -lm $(MBEDTLS_LIBS)

BUILD_DIR := build

LIB_SRCS = config.c secret.c utils/fs_util.c utils/cJSON.c utils/mongoose.c utils/http_client.c provider/provider.c provider/openai.c extension/memory.c extension/skills.c extension/shell.c extension/lua_tool.c extension/tools.c extension/tool_worker.c extension/cron.c
APP_SRCS = main.c claw.c agent.c channel/channel.c channel/tui.c channel/wechat.c channel/wecom.c channel/mqtt.c

LIB_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(LIB_SRCS))
APP_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(APP_SRCS))
DEPS := $(LIB_OBJS:.o=.d) $(APP_OBJS:.o=.d)
TEST_SRCS := $(wildcard tests/test_*.c)
TEST_BINS := $(patsubst tests/%.c,$(BUILD_DIR)/%,$(TEST_SRCS))

all: $(PROG)

$(PROG): $(APP_OBJS) $(LIB_OBJS)
	$(CC) $(APP_OBJS) $(LIB_OBJS) $(LDFLAGS) $(LDLIBS) -o $@

$(BUILD_DIR)/utils/cJSON.o: utils/cJSON.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(VENDOR_CFLAGS) -c $< -o $@

$(BUILD_DIR)/utils/mongoose.o: utils/mongoose.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(VENDOR_CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(DEPS)

$(BUILD_DIR)/test_%: tests/test_%.c $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB_OBJS) $(LDFLAGS) $(LDLIBS) -o $@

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
