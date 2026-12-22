# ---------------------------------------------------------------------------
# PC 端 (x86_64) 构建 — 本机调试 / 流媒体链路验证用
#
#   用法:
#     make -f x64.mk           编译出 stream_server.x64
#     make -f x64.mk clean     清理 x64 产物
#
#   说明:
#     - 使用宿主机系统 gcc + 系统 OpenSSL, 不加 -EL (x86 为小端, ld -b binary
#       默认小端即可)。
#     - 内嵌资源与设备端完全一致 (index.html + 三份证书)。
# ---------------------------------------------------------------------------

CC      ?= gcc
LD      ?= ld
CFLAGS  ?= -O2 -g -Wall -Wextra
LDLIBS  ?= -lssl -lcrypto -lpthread

TARGET  := stream_server.x64
SRC     := stream_server.c
OBJDIR  := obj_x64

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
	$(LD) -r -b binary -o $@ $<

$(OBJDIR)/ca_cert.pem.o: config/plain_cert/ca_cert.pem
	@mkdir -p $(OBJDIR)
	$(LD) -r -b binary -o $@ $<

$(OBJDIR)/cam_cert.pem.o: config/plain_cert/cam_cert.pem
	@mkdir -p $(OBJDIR)
	$(LD) -r -b binary -o $@ $<

$(OBJDIR)/cam_key.pem.o: config/plain_cert/cam_key.pem
	@mkdir -p $(OBJDIR)
	$(LD) -r -b binary -o $@ $<

$(TARGET): $(SRC) $(EMBED_OBJS)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(EMBED_OBJS) $(LDLIBS)

clean:
	rm -rf $(TARGET) $(OBJDIR)

.PHONY: all clean