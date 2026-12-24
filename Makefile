CROSS_COMPILE ?=
ifeq ($(origin CC),default)
CC := $(if $(CROSS_COMPILE),$(CROSS_COMPILE)gcc,cc)
endif
PKG_CONFIG ?= pkg-config
PROG ?= iot-claw
DEBUG ?= 0
LTO ?= 1
TLS ?= wolfssl
ENABLE_LUA ?= 0

IS_CROSS := $(if $(or $(CROSS_COMPILE),$(PKG_CONFIG_SYSROOT_DIR),$(STAGING_DIR)),1,0)
USE_PKG_CONFIG := $(if $(filter 0,$(IS_CROSS)),1,$(if $(or $(PKG_CONFIG_LIBDIR),$(PKG_CONFIG_SYSROOT_DIR),$(PKG_CONFIG_PATH),$(filter-out pkg-config,$(PKG_CONFIG))),1,0))

ifeq ($(TLS),wolfssl)
ifeq ($(USE_PKG_CONFIG),1)
WOLFSSL_PC := $(if $(filter 0,$(IS_CROSS)),PKG_CONFIG_PATH="$${PKG_CONFIG_PATH:+$${PKG_CONFIG_PATH}:}/usr/local/lib/pkgconfig" $(PKG_CONFIG),$(PKG_CONFIG))
WOLFSSL_INCLUDEDIR := $(shell $(WOLFSSL_PC) --variable=includedir wolfssl 2>/dev/null)
WOLFSSL_PC_CFLAGS := $(shell $(WOLFSSL_PC) --cflags wolfssl 2>/dev/null)
WOLFSSL_PC_LIBS := $(shell $(WOLFSSL_PC) --libs wolfssl 2>/dev/null)
endif
WOLFSSL_INC_DIR := $(if $(and $(PKG_CONFIG_SYSROOT_DIR),$(filter $(PKG_CONFIG_SYSROOT_DIR)%,$(WOLFSSL_INCLUDEDIR))),$(WOLFSSL_INCLUDEDIR),$(PKG_CONFIG_SYSROOT_DIR)$(WOLFSSL_INCLUDEDIR))
WOLFSSL_INC_FLAG := $(if $(WOLFSSL_INCLUDEDIR),-I$(WOLFSSL_INC_DIR)/wolfssl,$(if $(STAGING_DIR),-I$(STAGING_DIR)/usr/include/wolfssl,$(if $(filter 0,$(IS_CROSS)),-I/usr/include/wolfssl,)))
WOLFSSL_CFLAGS ?= $(strip $(WOLFSSL_INC_FLAG) $(WOLFSSL_PC_CFLAGS) -include wolfssl/options.h)
WOLFSSL_LIBS ?= $(if $(WOLFSSL_PC_LIBS),$(WOLFSSL_PC_LIBS),-lwolfssl)
TLS_CPPFLAGS := -DMG_TLS=MG_TLS_WOLFSSL -DOPENSSL_VERSION_NUMBER=0x10100000L $(WOLFSSL_CFLAGS)
TLS_LIBS := $(WOLFSSL_LIBS)
else ifeq ($(TLS),mbedtls)
ifeq ($(USE_PKG_CONFIG),1)
MBEDTLS_PC_CFLAGS := $(shell $(PKG_CONFIG) --cflags mbedtls mbedx509 mbedcrypto 2>/dev/null)
MBEDTLS_PC_LIBS := $(shell $(PKG_CONFIG) --libs mbedtls mbedx509 mbedcrypto 2>/dev/null)
endif
MBEDTLS_CFLAGS ?= $(MBEDTLS_PC_CFLAGS)
MBEDTLS_LIBS ?= $(if $(MBEDTLS_PC_LIBS),$(MBEDTLS_PC_LIBS),-lmbedtls -lmbedx509 -lmbedcrypto)
TLS_CPPFLAGS := -DMG_TLS=MG_TLS_MBED $(MBEDTLS_CFLAGS)
TLS_LIBS := $(MBEDTLS_LIBS)
else ifeq ($(TLS),openssl)
ifeq ($(USE_PKG_CONFIG),1)
OPENSSL_PC_CFLAGS := $(shell $(PKG_CONFIG) --cflags openssl 2>/dev/null)
OPENSSL_PC_LIBS := $(shell $(PKG_CONFIG) --libs openssl 2>/dev/null)
endif
OPENSSL_CFLAGS ?= $(OPENSSL_PC_CFLAGS)
OPENSSL_LIBS ?= $(if $(OPENSSL_PC_LIBS),$(OPENSSL_PC_LIBS),-lssl -lcrypto)
TLS_CPPFLAGS := -DMG_TLS=MG_TLS_OPENSSL $(OPENSSL_CFLAGS)
TLS_LIBS := $(OPENSSL_LIBS)
else ifeq ($(TLS),builtin)
TLS_CPPFLAGS := -DMG_TLS=MG_TLS_BUILTIN
TLS_LIBS :=
else
$(error Unsupported TLS=$(TLS) (expected: wolfssl, mbedtls, openssl, builtin))
endif

ifeq ($(ENABLE_LUA),1)
ifeq ($(USE_PKG_CONFIG),1)
LUA_PC_PKG := $(shell if $(PKG_CONFIG) --exists lua5.1 2>/dev/null; then echo lua5.1; elif $(PKG_CONFIG) --exists lua-5.1 2>/dev/null; then echo lua-5.1; elif $(PKG_CONFIG) --exists 'lua >= 5.1' 'lua < 5.2' 2>/dev/null; then echo lua; fi)
LUA_PC_CFLAGS := $(if $(LUA_PC_PKG),$(shell $(PKG_CONFIG) --cflags $(LUA_PC_PKG) 2>/dev/null))
LUA_PC_LIBS := $(if $(LUA_PC_PKG),$(shell $(PKG_CONFIG) --libs $(LUA_PC_PKG) 2>/dev/null))
endif
LUA_CFLAGS ?= $(if $(LUA_PC_CFLAGS),$(LUA_PC_CFLAGS),$(if $(filter 0,$(IS_CROSS)),-I/usr/include/lua5.1,))
LUA_LIBS ?= $(if $(LUA_PC_LIBS),$(LUA_PC_LIBS),-llua5.1)
LUA_CPPFLAGS := -DCLAW_ENABLE_LUA=1 $(LUA_CFLAGS)
LUA_SRCS := extension/lua_tool.c
else ifeq ($(ENABLE_LUA),0)
LUA_CPPFLAGS := -DCLAW_ENABLE_LUA=0
LUA_LIBS :=
LUA_SRCS :=
else
$(error Unsupported ENABLE_LUA=$(ENABLE_LUA) (expected: 0 or 1))
endif

SIZE_CFLAGS := -Os -ffunction-sections -fdata-sections -fvisibility=hidden -fno-asynchronous-unwind-tables -fno-unwind-tables
SIZE_LDFLAGS := -Wl,--gc-sections
ifeq ($(DEBUG),1)
OPT_CFLAGS ?= -O2 -g
STRIP_LDFLAGS :=
else
OPT_CFLAGS ?= $(SIZE_CFLAGS)
STRIP_LDFLAGS := -s
ifeq ($(LTO),1)
OPT_CFLAGS += -flto=auto
SIZE_LDFLAGS += -flto=auto
endif
endif

CFLAGS ?= $(OPT_CFLAGS) -Wall -Wextra -Werror
LDFLAGS ?= $(STRIP_LDFLAGS)
LDLIBS ?=

ALL_CPPFLAGS := -I. $(TLS_CPPFLAGS) -DMG_MAX_RECV_SIZE=8388608 -DMG_ENABLE_POSIX_FS=0 -DMG_ENABLE_SSI=0 -DMG_ENABLE_DIRECTORY_LISTING=0 -D_GNU_SOURCE $(LUA_CPPFLAGS) $(CPPFLAGS)
ALL_CFLAGS := -std=gnu11 $(CFLAGS)
ALL_VENDOR_CFLAGS := -std=gnu11 $(if $(filter-out file default undefined,$(origin CFLAGS)),$(CFLAGS),$(OPT_CFLAGS))
ALL_LDFLAGS := $(SIZE_LDFLAGS) $(LDFLAGS)
ALL_LDLIBS := $(LUA_LIBS) -lpthread -lm $(TLS_LIBS) $(LDLIBS)

BUILD_DIR := build

LIB_SRCS = config.c secret.c utils/fs_util.c utils/cJSON.c utils/mongoose.c utils/http_client.c provider/provider.c provider/openai.c extension/memory.c extension/skills.c extension/shell.c $(LUA_SRCS) extension/tools.c extension/tool_worker.c extension/cron.c
APP_SRCS = main.c claw.c agent.c gateway.c channel/channel.c channel/tui.c channel/wechat.c channel/wecom.c channel/mqtt.c

LIB_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(LIB_SRCS))
APP_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(APP_SRCS))
DEPS := $(LIB_OBJS:.o=.d) $(APP_OBJS:.o=.d)
TEST_SRCS := $(wildcard tests/test_*.c)
TEST_BINS := $(patsubst tests/%.c,$(BUILD_DIR)/%,$(TEST_SRCS))

all: $(PROG)

$(PROG): $(APP_OBJS) $(LIB_OBJS)
	$(CC) $(APP_OBJS) $(LIB_OBJS) $(ALL_LDFLAGS) $(ALL_LDLIBS) -o $@

$(BUILD_DIR)/utils/cJSON.o: utils/cJSON.c
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CPPFLAGS) $(ALL_VENDOR_CFLAGS) -c $< -o $@

$(BUILD_DIR)/utils/mongoose.o: utils/mongoose.c
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CPPFLAGS) $(ALL_VENDOR_CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) -MMD -MP -c $< -o $@

-include $(DEPS) $(BUILD_DIR)/tests/fault_hooks.d

$(BUILD_DIR)/test_%: tests/test_%.c $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) $< $(LIB_OBJS) $(ALL_LDFLAGS) $(ALL_LDLIBS) -o $@

test-unit: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "RUN $$t"; $$t; done

ifneq ($(wildcard tests/test_integration.py),)
test-integration: $(PROG)
	ENABLE_LUA=$(ENABLE_LUA) python3 tests/test_integration.py ./$(PROG)
test: test-unit test-integration
else
test: test-unit
endif

clean:
	rm -rf $(BUILD_DIR) $(PROG)

# Native regression tests for failure paths. Requires a linker with --wrap.
.PHONY: test-faults
test-faults: $(BUILD_DIR)/iot-claw-faults
	python3 tests/faults.py $<

$(BUILD_DIR)/iot-claw-faults: $(APP_OBJS) $(LIB_OBJS) $(BUILD_DIR)/tests/fault_hooks.o
	$(CC) $^ $(ALL_LDFLAGS) -Wl,--wrap=provider_chat_stream_async,--wrap=skills_build_prompt,--wrap=fsync $(ALL_LDLIBS) -o $@
