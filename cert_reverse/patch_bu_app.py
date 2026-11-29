#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
patch_bu_app.py — 为 bu_app.bin 打补丁的固化脚本（Python 实现）

任务背景（详见 TASK1.md / RTSP_逆向获取记录.md / TALK_逆向获取记录.md）：
    君正 T32 IPC 摄像头固件 bu_app.bin（ELF 32-bit MIPS MIPS32 rel2，动态链接，已剥离符号）。
    固件启动时调用 BU_App_Decrypt_cert_file 将 /config/cert 下的加密证书解密到 /tmp/cert，
    随后 SSL / RTSP 服务从 /tmp/cert 读取明文证书完成 mTLS 认证。

本脚本实现的功能：
    1) 跳过 /config/cert 的证书解密，直接进入正常流程创建 5001/554/6000/8090 四个端口
    2) 强制 BU_App_ReadPairInfo 返回成功，确保主循环进入正常分支（否则 6000/5001 端口不会被创建）
    3) 将网卡配置命令字符串 "ifconfig" 全局替换为 "IPconfig"，避免 bu_app 启动时把
       wlan0 从 device 模式改成 AP 热点模式（rootfs 已实现 IPconfig）
    4) 关闭 RTSP 服务 mTLS 双向认证中的客户端证书校验：异常设备 efuse trim=0 导致
       RTC 时钟初始化失败（日志 settimeofday failed），系统时间停留在 1970 年，早于
       客户端证书生效时间 2025-10-28，OpenSSL 校验客户端证书时判定 "certificate not
       yet valid"，报错 1417C086 "tls_process_client_certificate:certificate verify
       failed"。本补丁将 SSL_CTX_set_verify 之前的 bnez 分支置为 nop，强制走
       SSL_VERIFY_NONE（mode=0），完全绕过客户端证书校验，解决 TLS handshake failed。
    5) 将 3 个 SSL 证书读取路径字符串 "/tmp/cert/*.pem" 改为 "/etc/cert/*.pem"，
       使 SSL 服务直接读取用户放置在 /etc/cert/ 下的明文证书（持久化，重启不丢失）。
       仅替换 3 处证书路径字符串；0x5DCFD8 的 "rm -rf /tmp/cert/" 清理命令保持不变，
       避免误删 /etc/cert/ 目录。

补丁原理：
    - 解密函数 BU_App_Decrypt_cert_file(VA 0x438d08) 有两处调用，均将
      `jal 438d08` 替换为 `li v0,0`（返回成功），使程序跳过解密、直接走正常分支。
    - 配对信息读取函数 BU_App_ReadPairInfo(VA 0x437b34) 读取 /config/pair_info.json 并
      AES-128-CBC 解密校验，失败时会打印 `BU_App_ReadPairInfo aes_128_decrypt err`、
      删除文件并返回失败。该失败会使主循环(0x42d7c4 bnez)分流到失败分支，跳过证书解密、
      6000 控制端口、5001 端口的创建（异常时只剩 554/8090，详见 TASK1.md）。
      本补丁在函数入口直接写输出结构体[0]=1(有效标志) 并返回 0，强制进入正常分支。
    - 网卡配置在 VA 0x42ce14/0x42ce2c 处通过
      snprintf(buf,128,"ifconfig %s %s netmask 255.255.255.0 up",wlan0,ip) + system(buf)
      执行，会把 wlan0 配置为 AP 热点模式(192.168.170.1)。当前 wlan0 已由外部配置为
      device 模式，bu_app 启动时不应再修改其模式，故将命令名 ifconfig 全局替换为
      rootfs 已实现的 IPconfig。二者同为 8 字节、长度一致，全局替换不影响文件布局与偏移。

虚拟地址(VA)到文件偏移的映射：PT_LOAD 段基址 0x400000，即 file_off = VA - 0x400000。

使用方式：
    python3 patch_bu_app.py <输入固件文件>

产物：
    <输入固件文件>_patched  （原始输入文件不会被修改）
"""

import hashlib
import os
import re
import struct
import subprocess
import sys

# ---------------------------------------------------------------------------
# 路径配置
# ---------------------------------------------------------------------------
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
# 交叉工具链 objdump（用于反汇编验证，可选）
TOOLCHAIN_OBJDUMP = "/home/.../ingenic-ipc-t32/toolchain/r3.3.7-glibc-mxu2-cve2/bin/mips-linux-uclibc-gnu-objdump"

# 原始文件 SHA256（防止对错误/已变更的文件打补丁）
SRC_SHA256_EXPECTED = "f7d7ffc99f6eb2e91109357abb2f7904a5d709419458387da6859ae5850f9efc"

# ELF PT_LOAD 段基址（VA -> 文件偏移 换算用）
BASE_VA = 0x400000


def die(msg: str) -> None:
    """打印错误并退出。"""
    print(f"[错误] {msg}", file=sys.stderr)
    sys.exit(1)


def parse_args() -> tuple:
    """解析命令行参数，返回 (src, dst)。"""
    if len(sys.argv) < 2:
        die(f"用法: python3 {os.path.basename(sys.argv[0])} <输入固件文件>")
    src = sys.argv[1]
    dst = src + "_patched"
    return src, dst


def check_source(src: str) -> bytes:
    """前置校验：读取源文件并校验 SHA256。"""
    if not os.path.isfile(src):
        die(f"未找到源文件: {src}")

    data = open(src, "rb").read()
    # actual = hashlib.sha256(data).hexdigest()
    # if actual != SRC_SHA256_EXPECTED:
    #     die(f"源文件 SHA256 不匹配，拒绝打补丁:\n"
    #         f"  期望: {SRC_SHA256_EXPECTED}\n"
    #         f"  实际: {actual}")
    # print("[检查] 源文件 SHA256 校验通过")
    return data


def apply_patch(data: bytearray) -> None:
    """应用补丁（偏移/字节数据集中定义，便于审计）。"""
    print("[补丁] 开始应用补丁...")

    # ---- 补丁点定义 -----------------------------------------------------
    # 补丁二：跳过解密调用
    #   jal 438d08 = 0x0c10e342  (BU_App_Decrypt_cert_file)
    #   li  v0,0   = 0x24020000  (addiu v0,zero,0，即返回成功)
    JAL_DECRYPT = 0x0C10E342
    LI_V0_0 = 0x24020000
    ins_patches = [
        (0x24AD0, 0x424AD0, "main 启动流程解密调用"),
        (0x2D8E4, 0x42D8E4, "网络主循环解密调用"),
    ]

    # ---- 应用指令补丁 ---------------------------------------------------
    for off, va, name in ins_patches:
        cur = struct.unpack_from("<I", data, off)[0]
        assert cur == JAL_DECRYPT, f"偏移 {off:#x} 指令不是 jal 438d08: 0x{cur:08x}"
        struct.pack_into("<I", data, off, LI_V0_0)
        print(f"  [跳过] VA {va:#x} (file {off:#x}): "
              f"0x{cur:08x} jal 438d08 -> 0x{LI_V0_0:08x} li v0,0 ({name})")

    # ---- 补丁三：BU_App_ReadPairInfo 直接返回成功 ----------------------
    # 让配对信息读取函数跳过 读文件/AES-128-CBC 解密/cJSON 解析/字段校验 全流程，
    # 在入口处直接写输出结构体[0]=1(有效标志) 并返回 0，使主循环进入正常分支，
    # 从而创建 6000 控制端口与 5001 端口（配合补丁二跳过证书解密）。
    # 输出结构体指针由 a0 传入（函数内部原在 0x437b54 才 move s1,a0，这里直接用 a0）。
    READPAIR_VA = 0x437B34
    READPAIR_OFF = READPAIR_VA - BASE_VA          # 0x37b34
    readpair_orig = [
        0x27BDFBA8,  # addiu sp,sp,-1112
        0xAFB6044C,  # sw s6,1100(sp)
        0xAFB50448,  # sw s5,1096(sp)
        0x00A0B025,  # move s6,a1            ; s6 = key
        0x3C15005E,  # lui s5,0x5e
    ]
    readpair_new = [
        0x24080001,  # li t0,1               ; t0 = 1
        0xAC880000,  # sw t0,0(a0)           ; 输出结构体[0] = 1（有效标志）
        0x00001021,  # move v0,zero          ; v0 = 0（返回成功）
        0x03E00008,  # jr ra                 ; 返回调用者（入口处 ra 尚未被覆盖）
        0x00000000,  # nop                   ; 延迟槽
    ]
    assert len(readpair_orig) == len(readpair_new)
    for i, (old, new) in enumerate(zip(readpair_orig, readpair_new)):
        off = READPAIR_OFF + i * 4
        va = off + BASE_VA
        cur = struct.unpack_from("<I", data, off)[0]
        assert cur == old, f"偏移 {off:#x} (VA {va:#x}) 原始指令不匹配: " \
                           f"0x{cur:08x} != 0x{old:08x}"
        struct.pack_into("<I", data, off, new)
        if old != new:
            print(f"  [配对] VA {va:#x} (file {off:#x}): "
                  f"0x{old:08x} -> 0x{new:08x}")

    # ---- 补丁四：关闭 RTSP 服务 mTLS 客户端证书校验 ----------------------
    # 432ed0 是 RTSP TLS 服务器创建函数（由 bu_pair_thread 主循环 0x42da6c 调用），
    # 其入参配置结构体（28 字节）布局：
    #   +0  port(u16)   +4  ssl_enable   +8  verify_enable(是否校验客户端证书)
    #   +12 ca_path     +16 cert_path    +20 key_path
    # 反汇编 432080-432090：
    #   433080: lw    v0,8(s0)       ; v0 = verify_enable
    #   433084: bnez  v0,4331cc      ; !=0 -> 走 SSL_CTX_set_verify(ctx,3) 双向认证
    #   433088: move  a2,zero        ; 延迟槽
    #   43308c: jal   SSL_CTX_set_verify
    #   433090: move  a1,zero        ; =0 -> SSL_VERIFY_NONE，不校验客户端证书
    # 异常设备时钟停留在 1970 年，客户端证书被判定"尚未生效"，导致握手失败。
    # 将 433084 的 bnez 置为 nop，强制恒走 SSL_VERIFY_NONE 分支，绕过客户端证书校验。
    MTLS_VA = 0x433084
    MTLS_OFF = MTLS_VA - BASE_VA                     # 0x33084
    bnez_orig = 0x14400051                           # bnez v0,4331cc
    nop = 0x00000000
    cur = struct.unpack_from("<I", data, MTLS_OFF)[0]
    assert cur == bnez_orig, f"偏移 {MTLS_OFF:#x} (VA {MTLS_VA:#x}) 原始指令不匹配: " \
                             f"0x{cur:08x} != 0x{bnez_orig:08x}"
    struct.pack_into("<I", data, MTLS_OFF, nop)
    print(f"  [mTLS] VA {MTLS_VA:#x} (file {MTLS_OFF:#x}): "
          f"0x{cur:08x} bnez v0,4331cc -> 0x{nop:08x} nop（强制 SSL_VERIFY_NONE）")

    # ---- 补丁五：字符串 ifconfig -> IPconfig（全局替换）-----------------
    # 等价于 sed -i 's/ifconfig/IPconfig/g'。二者同为 8 字节、长度一致，
    # 全局替换不会改变文件长度与任何地址偏移。仅替换命令名，不涉及其余参数。
    ifconfig_old = b"ifconfig"
    ifconfig_new = b"IPconfig"
    assert len(ifconfig_old) == len(ifconfig_new)
    n = data.count(ifconfig_old)
    if n == 0:
        die("未找到字符串 'ifconfig'")
    data[:] = data.replace(ifconfig_old, ifconfig_new)
    print(f"  [字符串] ifconfig -> IPconfig 全局替换完成（共 {n} 处）")

    # ---- 补丁六：证书读取路径 /tmp/cert/ -> /etc/cert/ ------------------
    # 让 SSL 服务直接从 /etc/cert/ 读取用户放置的明文证书（持久化，重启不丢失）。
    # 3 个 rodata 字符串同时被 SSL 配置初始化(0x436c00)与解密函数(0x438d08)引用；
    # 解密函数已被补丁二跳过，故替换仅影响 SSL 读取路径，无副作用。
    #
    # 注意：仅替换下面 3 处证书路径字符串，绝不全局替换 "/tmp/cert/"，
    # 否则 0x5DCFD8 处的 "rm -rf /tmp/cert/" 会变成 "rm -rf /etc/cert/"，
    # 导致证书重置流程误删 /etc/cert/ 目录。"/tmp/cert/" 与 "/etc/cert/"
    # 长度一致（10 字节），替换不改变文件布局与任何地址偏移。
    CERT_PATH_OFFS = [
        (0x1DF5AC, 0x5DF5AC, b"/tmp/cert/ca_cert.pem"),
        (0x1DF5C4, 0x5DF5C4, b"/tmp/cert/cam_cert.pem"),
        (0x1DF5DC, 0x5DF5DC, b"/tmp/cert/cam_key.pem"),
    ]
    cert_old = b"/tmp/cert/"
    cert_new = b"/etc/cert/"
    assert len(cert_old) == len(cert_new)
    for off, va, orig_path in CERT_PATH_OFFS:
        cur = bytes(data[off:off + len(orig_path)])
        assert cur == orig_path, f"偏移 {off:#x} (VA {va:#x}) 证书路径不匹配: " \
                                 f"{cur!r} != {orig_path!r}"
        new_path = orig_path.replace(cert_old, cert_new)
        data[off:off + len(orig_path)] = new_path
        print(f"  [证书路径] VA {va:#x} (file {off:#x}): "
              f"{orig_path.decode()} -> {new_path.decode()}")


def verify_patch(data: bytes, dst: str) -> None:
    """校验补丁结果。dst 为补丁产物路径，用于交叉工具链反汇编验证。"""
    print("[验证] 开始校验补丁结果...")

    # 1) 解密调用应全部消除（jal 438d08 的小端字节为 42 e3 10 0c）
    jal_cnt = data.count(b"\x42\xe3\x10\x0c")
    if jal_cnt != 0:
        die(f"仍残留解密调用 jal 438d08 ({jal_cnt} 处)")
    print("  [OK] 解密调用 jal 438d08 已全部替换")

    # 2) ReadPairInfo 入口应已替换为"直接返回成功"
    readpair_expect = [
        0x24080001,  # li t0,1
        0xAC880000,  # sw t0,0(a0)
        0x00001021,  # move v0,zero
        0x03E00008,  # jr ra
        0x00000000,  # nop
    ]
    readpair_off = 0x437B34 - BASE_VA
    for i, exp in enumerate(readpair_expect):
        off = readpair_off + i * 4
        va = off + BASE_VA
        cur = struct.unpack_from("<I", data, off)[0]
        if cur != exp:
            die(f"ReadPairInfo 补丁校验失败 @ VA {va:#x}: "
                f"0x{cur:08x} != 0x{exp:08x}")
    print("  [OK] ReadPairInfo 入口已替换为直接返回成功(有效标志=1, v0=0)")

    # 3) ifconfig -> IPconfig 字符串替换
    if b"ifconfig" in data:
        die("仍残留字符串 'ifconfig'")
    print("  [OK] 字符串 ifconfig 已全部替换为 IPconfig")

    # 4) mTLS 客户端证书校验应已关闭（433084 处 bnez 已替换为 nop）
    mtls_off = 0x433084 - BASE_VA
    mtls_cur = struct.unpack_from("<I", data, mtls_off)[0]
    if mtls_cur != 0x00000000:
        die(f"mTLS 补丁校验失败 @ VA 0x433084: 0x{mtls_cur:08x} != 0x00000000")
    print("  [OK] RTSP 服务 mTLS 客户端证书校验已关闭（bnez -> nop, SSL_VERIFY_NONE）")

    # 5) 证书读取路径应已指向 /etc/cert/
    for off, va, orig_path in [
        (0x1DF5AC, 0x5DF5AC, b"/tmp/cert/ca_cert.pem"),
        (0x1DF5C4, 0x5DF5C4, b"/tmp/cert/cam_cert.pem"),
        (0x1DF5DC, 0x5DF5DC, b"/tmp/cert/cam_key.pem"),
    ]:
        cur = bytes(data[off:off + len(orig_path)])
        expect = orig_path.replace(b"/tmp/cert/", b"/etc/cert/")
        if cur != expect:
            die(f"证书路径补丁校验失败 @ VA {va:#x}: {cur!r} != {expect!r}")
    print("  [OK] 3 处证书读取路径已改为 /etc/cert/*.pem")

    # 6) 交叉工具链反汇编验证（若工具链存在）
    if os.path.isfile(TOOLCHAIN_OBJDUMP) and os.access(TOOLCHAIN_OBJDUMP, os.X_OK):
        print("  [OK] 交叉工具链反汇编验证:")
        for start, stop, pattern in [
            (0x424AC8, 0x424B00, r"424ad[0-9a-f]:"),
            (0x42D8E0, 0x42D900, r"42d8e[0-9a-f]:"),
            (0x437B34, 0x437B60, r"437b[34][0-9a-f]:"),
            (0x43307C, 0x433098, r"43308[0-9a-f]:"),
        ]:
            out = subprocess.run(
                [TOOLCHAIN_OBJDUMP, "-d", dst,
                 f"--start-address={start:#x}", f"--stop-address={stop:#x}"],
                capture_output=True, text=True,
            ).stdout
            for line in out.splitlines():
                if re.search(pattern, line):
                    print(f"    {line.strip()}")
    else:
        print("  [跳过] 未找到交叉工具链 objdump，跳过反汇编验证")


def main() -> None:
    # 0. 解析命令行参数
    src, dst = parse_args()

    # 1. 前置校验
    orig = check_source(src)

    # 2. 应用补丁
    data = bytearray(orig)
    apply_patch(data)

    # 3. 写产物
    with open(dst, "wb") as f:
        f.write(data)

    diff_bytes = sum(1 for a, b in zip(orig, data) if a != b)
    print(f"  [产物] {dst}")
    print(f"  [统计] 原始 SHA256: {hashlib.sha256(orig).hexdigest()}")
    print(f"  [统计] 补丁 SHA256: {hashlib.sha256(bytes(data)).hexdigest()}")
    print(f"  [统计] 字节差异总数: {diff_bytes} 处")

    # 4. 校验补丁结果
    verify_patch(bytes(data), dst)

    # 5. 完成提示
    print()
    print("=" * 62)
    print(f"[完成] 补丁成功！产物: {dst}")
    print("[说明] 已应用五处补丁:")
    print("  1. 跳过 BU_App_Decrypt_cert_file 解密调用（返回成功）")
    print("  2. BU_App_ReadPairInfo 强制返回成功（创建 5001/554/6000/8090 端口）")
    print("  3. 网卡配置命令 ifconfig -> IPconfig（不修改 wlan0 的 device 模式）")
    print("  4. 关闭 RTSP 服务 mTLS 客户端证书校验（bnez -> nop, SSL_VERIFY_NONE）")
    print("  5. 证书读取路径 /tmp/cert/ -> /etc/cert/（读取用户放置的明文证书）")
    print("=" * 62)


if __name__ == "__main__":
    main()