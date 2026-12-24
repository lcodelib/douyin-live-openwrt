CC      = gcc
QJS_DIR = third_party/quickjs
QJS_A   = $(QJS_DIR)/libquickjs.a
CFLAGS  = -std=c11 -O2 -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE -I$(QJS_DIR)
LDLIBS  = $(QJS_A) -lcurl -lssl -lcrypto -lz -lm -ldl -lpthread

SIGN_JS = /home/max/DouyinBarrage/sign.js
SRCS    = src/main.c src/http.c src/sign.c src/pb.c src/ws.c src/service.c src/voice.c src/gbk_table.c src/sign_embed.c
BIN     = douyin-live

RV_HOST  = /home/max/RockChip/luckfox-pico/sysdrv/source/buildroot/buildroot-2023.02.6/output/host
RV_SYS   = $(RV_HOST)/arm-buildroot-linux-uclibcgnueabihf/sysroot
RV_CC    = $(RV_HOST)/bin/arm-rockchip830-linux-uclibcgnueabihf-gcc
RV_AR    = $(RV_HOST)/bin/arm-rockchip830-linux-uclibcgnueabihf-ar
CURL_A   = third_party/curl-arm/lib/libcurl.a
SSL_A    = $(RV_SYS)/usr/lib/libssl.a
CRYPTO_A = $(RV_SYS)/usr/lib/libcrypto.a
Z_A      = third_party/zlib-arm/lib/libz.a
ATOMIC_A = $(RV_SYS)/lib/libatomic.a
QJS_A_ARM = $(QJS_DIR)/libquickjs-arm.a
BIN_ARM  = douyin-live-rv1103

MT_SDK    = /home/max/mt7628-toolchain/openwrt-sdk-21.02.7-ramips-mt76x8_gcc-8.4.0_musl.Linux-x86_64
MT_TC     = $(MT_SDK)/staging_dir/toolchain-mipsel_24kc_gcc-8.4.0_musl
MT_CC     = $(MT_TC)/bin/mipsel-openwrt-linux-musl-gcc
MT_AR     = $(MT_TC)/bin/mipsel-openwrt-linux-musl-ar
MT_PREFIX = third_party/mips-prefix
CURL_A_MIPS   = third_party/curl-mips/lib/libcurl.a
SSL_A_MIPS    = $(MT_PREFIX)/lib/libssl.a
CRYPTO_A_MIPS = $(MT_PREFIX)/lib/libcrypto.a
Z_A_MIPS      = $(MT_PREFIX)/lib/libz.a
ATOMIC_A_MIPS = $(MT_TC)/lib/libatomic.a
QJS_A_MIPS    = $(QJS_DIR)/libquickjs-mips.a
BIN_MIPS      = douyin-live-mt7628
MT_CFLAGS     = $(CFLAGS) -I$(MT_PREFIX)/include -Ithird_party/curl-mips/include

CC15_SDK  = /home/max/mt7628-toolchain/OpenWrt-SDK-15.05.1-ramips-mt7628_gcc-4.8-linaro_uClibc-0.9.33.2.Linux-x86_64
CC15_TC   = $(CC15_SDK)/staging_dir/toolchain-mipsel_24kec+dsp_gcc-4.8-linaro_uClibc-0.9.33.2
CC15_CC   = $(CC15_TC)/bin/mipsel-openwrt-linux-uclibc-gcc
CC15_AR   = $(CC15_TC)/bin/mipsel-openwrt-linux-uclibc-ar
CC15_PREFIX   = third_party/cc15-prefix
CURL_A_CC15   = third_party/curl-cc15/lib/libcurl.a
SSL_A_CC15    = $(CC15_PREFIX)/lib/libssl.a
CRYPTO_A_CC15 = $(CC15_PREFIX)/lib/libcrypto.a
Z_A_CC15      = $(CC15_PREFIX)/lib/libz.a
ATOMIC_A_CC15 = $(CC15_TC)/lib/libatomic.a
QJS_A_CC15    = $(QJS_DIR)/libquickjs-cc15.a
BIN_CC15      = douyin-live-cc1505
CC15_CFLAGS   = $(CFLAGS) -I$(CC15_PREFIX)/include -Ithird_party/curl-cc15/include

.PHONY: all clean rv1103 mt7628 cc1505

all: $(BIN)

rv1103: $(BIN_ARM)

mt7628: $(BIN_MIPS)

cc1505: $(BIN_CC15)

$(QJS_A):
	$(MAKE) -C $(QJS_DIR) libquickjs.a

src/sign_embed.c: $(SIGN_JS) tools/embed_sign.py
	python3 tools/embed_sign.py $(SIGN_JS) $@

src/gbk_table.c src/gbk_table.h: tools/gen_gbk.py
	python3 tools/gen_gbk.py src/gbk_table.c src/gbk_table.h

$(BIN): $(SRCS) $(QJS_A) src/gbk_table.h
	$(CC) $(CFLAGS) -s -o $@ $(SRCS) $(LDLIBS)

$(QJS_A_ARM):
	if [ -f $(QJS_DIR)/libquickjs.a ]; then cp -a $(QJS_DIR)/libquickjs.a $(QJS_DIR)/libquickjs-host.a; fi
	CPATH=$(CURDIR)/third_party/uclibc-compat \
	$(MAKE) -C $(QJS_DIR) libquickjs.a \
		CROSS_PREFIX=arm-rockchip830-linux-uclibcgnueabihf- \
		CC=$(RV_CC) AR=$(RV_AR) \
		CONFIG_TEMPORAL_INTL= OBJDIR=.obj-arm
	mv $(QJS_DIR)/libquickjs.a $@
	if [ -f $(QJS_DIR)/libquickjs-host.a ]; then mv $(QJS_DIR)/libquickjs-host.a $(QJS_DIR)/libquickjs.a; fi

$(BIN_ARM): $(SRCS) $(QJS_A_ARM) $(CURL_A) src/gbk_table.h
	$(RV_CC) $(CFLAGS) -DDEFAULT_SIGN_JS=\"sign.js\" -s -o $@ $(SRCS) $(QJS_A_ARM) \
		$(CURL_A) $(SSL_A) $(CRYPTO_A) $(Z_A) $(ATOMIC_A) -lm -ldl -lpthread

$(QJS_A_MIPS):
	if [ -f $(QJS_DIR)/libquickjs.a ]; then cp -a $(QJS_DIR)/libquickjs.a $(QJS_DIR)/libquickjs-host.a; fi
	STAGING_DIR=$(MT_TC) \
	$(MAKE) -C $(QJS_DIR) libquickjs.a \
		CROSS_PREFIX=mipsel-openwrt-linux-musl- \
		CC=$(MT_CC) AR=$(MT_AR) \
		CONFIG_TEMPORAL_INTL= OBJDIR=.obj-mips
	mv $(QJS_DIR)/libquickjs.a $@
	if [ -f $(QJS_DIR)/libquickjs-host.a ]; then mv $(QJS_DIR)/libquickjs-host.a $(QJS_DIR)/libquickjs.a; fi

$(BIN_MIPS): $(SRCS) $(QJS_A_MIPS) $(CURL_A_MIPS) $(SSL_A_MIPS) $(CRYPTO_A_MIPS) $(Z_A_MIPS) src/gbk_table.h
	STAGING_DIR=$(MT_TC) \
	$(MT_CC) $(MT_CFLAGS) -DDEFAULT_SIGN_JS=\"sign.js\" -s -o $@ $(SRCS) $(QJS_A_MIPS) \
		$(CURL_A_MIPS) $(SSL_A_MIPS) $(CRYPTO_A_MIPS) $(Z_A_MIPS) $(ATOMIC_A_MIPS) -lm -ldl -lpthread

$(QJS_A_CC15):
	if [ -f $(QJS_DIR)/libquickjs.a ]; then cp -a $(QJS_DIR)/libquickjs.a $(QJS_DIR)/libquickjs-host.a; fi
	CFLAGS=-std=gnu99 \
	CPATH=$(CURDIR)/third_party/uclibc-compat:$(CURDIR)/third_party/gcc48-compat \
	$(MAKE) -C $(QJS_DIR) libquickjs.a \
		CROSS_PREFIX=mipsel-openwrt-linux-uclibc- \
		CC=$(CC15_CC) AR=$(CC15_AR) \
		CONFIG_TEMPORAL_INTL= OBJDIR=.obj-cc15
	mv $(QJS_DIR)/libquickjs.a $@
	if [ -f $(QJS_DIR)/libquickjs-host.a ]; then mv $(QJS_DIR)/libquickjs-host.a $(QJS_DIR)/libquickjs.a; fi

$(BIN_CC15): $(SRCS) $(QJS_A_CC15) $(CURL_A_CC15) $(SSL_A_CC15) $(CRYPTO_A_CC15) $(Z_A_CC15) src/cc15_compat.c src/gbk_table.h
	$(CC15_CC) $(CC15_CFLAGS) -DDEFAULT_SIGN_JS=\"sign.js\" -s -o $@ $(SRCS) src/cc15_compat.c $(QJS_A_CC15) \
		$(CURL_A_CC15) $(SSL_A_CC15) $(CRYPTO_A_CC15) $(Z_A_CC15) $(ATOMIC_A_CC15) -lm -ldl -lpthread

clean:
	rm -f $(BIN) $(BIN_ARM) $(BIN_MIPS) $(BIN_CC15) src/sign_embed.c src/gbk_table.c src/gbk_table.h
