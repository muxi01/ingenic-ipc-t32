# ---------------------------------------------------------------------------
# 君正 T32 设备端 (MIPS32r2 小端) 交叉编译 — 最终部署产物
#
#   用法:
#     make -f t32.mk           编译出 stream_server.t32
#     make -f t32.mk clean     清理 t32 产物
#
#   说明:
#     - 工具链前缀 mips-linux-uclibc-gnu-, 采用全路径, 无需先 source 环境脚本。
#     - T32 为小端 MIPS, 内嵌资源经 ld -b binary 生成 .o 需显式 -EL。
#     - 使用君正官方交叉编译的 OpenSSL (rtsps 客户端认证 / 对讲 mTLS)。
# ---------------------------------------------------------------------------

TOOLCHAIN_DIR ?= /home/xialixin/ipc/toolchain/r3.3.7-glibc-mxu2-cve2
OPENSSL_DIR   ?= /home/xialixin/ipc/official/install

CROSS_PREFIX := $(TOOLCHAIN_DIR)/bin/mips-linux-uclibc-gnu-
CC           := $(CROSS_PREFIX)gcc
LD           := $(CROSS_PREFIX)ld
STRIP        := $(CROSS_PREFIX)strip

CFLAGS  ?= -O2 -g -Wall -Wextra
CFLAGS  += -I$(OPENSSL_DIR)/include
# -L 必须位于 -l 之前, 否则 ld 找不到库
LDLIBS  := -L$(OPENSSL_DIR)/lib -lssl -lcrypto -lpthread
LD_BFLAGS := -EL

TARGET  := stream_server.t32
SRC     := stream_server.c
OBJDIR  := obj_t32

# 内嵌资源：HTML 页面与安全认证文件
EMBED_FILES := index.html \
               config/plain_cert/ca_cert.pem \
               config/plain_cert/cam_cert.pem \
               config/plain_cert/cam_key.pem

# 每个文件通过 ld -r -b binary 生成 .o，符号名由输入文件路径派生
EMBED_OBJS := $(addprefix $(OBJDIR)/, $(addsuffix .o, $(notdir $(EMBED_FILES))))

all: $(TARGET)

$(OBJDIR)/index.html.o: index.html
	@mkdir -p $(OBJDIR)
	$(LD) $(LD_BFLAGS) -r -b binary -o $@ $<

$(OBJDIR)/ca_cert.pem.o: config/plain_cert/ca_cert.pem
	@mkdir -p $(OBJDIR)
	$(LD) $(LD_BFLAGS) -r -b binary -o $@ $<

$(OBJDIR)/cam_cert.pem.o: config/plain_cert/cam_cert.pem
	@mkdir -p $(OBJDIR)
	$(LD) $(LD_BFLAGS) -r -b binary -o $@ $<

$(OBJDIR)/cam_key.pem.o: config/plain_cert/cam_key.pem
	@mkdir -p $(OBJDIR)
	$(LD) $(LD_BFLAGS) -r -b binary -o $@ $<

$(TARGET): $(SRC) $(EMBED_OBJS)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(EMBED_OBJS) $(LDLIBS)

clean:
	rm -rf $(TARGET) $(OBJDIR)

.PHONY: all clean