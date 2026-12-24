CC ?= cc
UNAME_S := $(shell uname -s)

ifeq ($(UNAME_S),Darwin)
  OPENSSL_PREFIX ?= $(shell brew --prefix openssl@3 2>/dev/null || echo /usr/local/opt/openssl@3)
  AMR_PREFIX     ?= $(shell brew --prefix opencore-amr 2>/dev/null || echo /usr/local/opt/opencore-amr)
endif

USE_AMR ?= 1
TLS_BACKEND ?= openssl

CFLAGS ?= -O2 -Wall -Wextra -Werror=implicit-function-declaration
CFLAGS += -std=c11 -D_POSIX_C_SOURCE=200809L -Isrc

ifeq ($(TLS_BACKEND),mbedtls)
  ifdef MBEDTLS_PREFIX
    CFLAGS  += -I$(MBEDTLS_PREFIX)/include
    LDFLAGS += -L$(MBEDTLS_PREFIX)/lib
  endif
  TLS_SRCS = src/tls_mbedtls.c
  TLS_LIBS = -lmbedtls -lmbedx509 -lmbedcrypto
else
  ifdef OPENSSL_PREFIX
    CFLAGS  += -I$(OPENSSL_PREFIX)/include
    LDFLAGS += -L$(OPENSSL_PREFIX)/lib
  endif
  TLS_SRCS = src/tls_openssl.c
  TLS_LIBS = -lssl -lcrypto
endif

ifeq ($(USE_AMR),1)
  CFLAGS += -DHAVE_AMR
  ifdef AMR_PREFIX
    CFLAGS  += -I$(AMR_PREFIX)/include
    LDFLAGS += -L$(AMR_PREFIX)/lib
  endif
  AMR_LIBS = -lopencore-amrnb
endif

LIBS = $(LDFLAGS) $(TLS_LIBS) $(AMR_LIBS) -lpthread

CORE_SRCS = \
	src/util.c \
	src/log.c \
	src/stats.c \
	src/health.c \
	src/failover.c \
	src/json.c \
	src/config.c \
	$(TLS_SRCS) \
	src/http.c \
	src/ws.c \
	src/audio.c \
	src/sip.c \
	src/handoff.c \
	src/ai.c \
	src/telegram.c \
	src/drive.c

BIN = airfiber-screener
TEST_BIN = test_all
TEST_WS_BIN = test_ws_rx
TEST_TG_BIN = test_tg_poll
# Sanitizers catch use-after-free in ws_poll_recv and friends; set WS_TEST_SAN= to disable.
WS_TEST_SAN ?= -fsanitize=address,undefined -fno-omit-frame-pointer
OPENWRT_TAG ?= ramips-mt76x8-25.12.5

.PHONY: all test openwrt clean

all: $(BIN)

$(BIN): $(CORE_SRCS) src/main.c
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

$(TEST_BIN): $(CORE_SRCS) tests/test_all.c
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

# ws.c is #included by the test and linked against stub TLS: no tls_*.c here.
$(TEST_WS_BIN): tests/test_ws_rx.c src/ws.c src/util.c src/log.c src/http.c
	$(CC) $(CFLAGS) -g $(WS_TEST_SAN) -o $@ tests/test_ws_rx.c src/util.c src/log.c src/http.c -lpthread

# telegram.c is #included by the test (static helpers) with stub TLS as well.
$(TEST_TG_BIN): tests/test_tg_poll.c src/telegram.c src/util.c src/log.c src/json.c src/http.c
	$(CC) $(CFLAGS) -g $(WS_TEST_SAN) -o $@ tests/test_tg_poll.c src/util.c src/log.c src/json.c src/http.c -lpthread

test: $(TEST_BIN) $(TEST_WS_BIN) $(TEST_TG_BIN)
	./$(TEST_BIN)
	./$(TEST_WS_BIN)
	./$(TEST_TG_BIN)

openwrt:
	mkdir -p build/openwrt
	docker build --platform=linux/amd64 --build-arg OPENWRT_TAG=$(OPENWRT_TAG) -f Dockerfile.openwrt -o type=local,dest=build/openwrt .
	ls -lh build/openwrt/$(BIN)

clean:
	rm -rf $(BIN) $(TEST_BIN) $(TEST_WS_BIN) $(TEST_TG_BIN) build *.o *.dSYM
