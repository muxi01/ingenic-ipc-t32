CC      ?= gcc
LD      ?= ld
CFLAGS  ?= -O2 -g -Wall -Wextra
LDLIBS  ?= -lssl -lcrypto -lpthread

# 交叉编译时 (先 source enviroment.sh, CC=mips-linux-uclibc-gnu-gcc) 启用 MIPS 专属配置:
#   - T32 为小端 MIPS, 内嵌资源经 ld -b binary 生成 .o 需显式 -EL
#   - 使用君正官方交叉编译的 OpenSSL (rtsps 客户端认证 / 对讲 mTLS)
# 主机 PC 验证时 (CC=gcc) 走系统默认 OpenSSL, 不加 -EL。
ifeq ($(findstring mips,$(CC)),mips)
LD_BFLAGS ?= -EL
OPENSSL_DIR ?= /home/xialixin/ipc/official/install
CFLAGS  += -I$(OPENSSL_DIR)/include
# -L 必须位于 -l 之前, 否则 ld 找不到库
LDLIBS  := -L$(OPENSSL_DIR)/lib $(LDLIBS)
endif

TARGET  := stream_server
SRC     := stream_server.c
OBJDIR  := obj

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