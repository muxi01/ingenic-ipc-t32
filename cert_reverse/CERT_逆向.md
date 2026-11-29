# bu_app.bin 补丁与端口创建分析总结

> 本文档记录对君正 T32 IPC 固件 `bu_app.bin` 补丁方案的逆向分析结论，
> 涵盖两个问题的根因定位与补丁：
> 1. 「5001/6000/8090 端口未创建」问题（SSL 阶段失败主动关闭 socket）；
> 2. RTSP 服务 mTLS 双向认证证书校验失败（`1417C086: certificate verify failed`）。

> 补丁产物 `bu_app.bin_patched` 已烧录验证通过，可正常拉流。

---

## 一、补丁现状（已正确应用并烧录验证通过）

补丁脚本 `patch_bu_app.py` 固化，产物 `bu_app.bin_patched` 已烧录验证，**可正常拉流**。共四处补丁：

### 1. 跳过证书解密（2 处 `jal 438d08` → `li v0,0`）

| 文件偏移 | 虚拟地址 (VA) | 位置 |
|---------|--------------|------|
| 0x24AD0 | 0x424AD0 | main 启动流程解密调用 |
| 0x2D8E4 | 0x42D8E4 | 网络主循环解密调用 |

`jal 438d08` = `0x0C10E342`（BU_App_Decrypt_cert_file），替换为 `li v0,0` = `0x24020000`（返回成功）。

### 2. BU_App_ReadPairInfo 强制返回成功（0x437B34，5 条指令）

在函数入口直接写输出结构体 `[0]=1`（有效标志）并返回 0，跳过读文件/AES-128-CBC 解密/cJSON 解析全流程，
使主循环进入正常分支，从而创建 6000 控制端口与 5001 端口。

| 虚拟地址 (VA) | 原始指令 | 补丁后 |
|--------------|---------|--------|
| 0x437B34 | addiu sp,sp,-1112 | li t0,1 |
| 0x437B38 | sw s6,1100(sp) | sw t0,0(a0) |
| 0x437B3C | sw s5,1096(sp) | move v0,zero |
| 0x437B40 | move s6,a1 | jr ra |
| 0x437B44 | lui s5,0x5e | nop |

### 3. 网卡配置命令 `ifconfig` → `IPconfig`（全局 1 处）

避免 bu_app 启动时把 wlan0 从 device 模式改成 AP 热点模式（rootfs 已实现 IPconfig）。
二者同为 8 字节、长度一致，全局替换不影响文件布局与偏移。

### 4. 关闭 RTSP 服务 mTLS 客户端证书校验（0x433084，1 条指令）

| 文件偏移 | 虚拟地址 (VA) | 原始指令 | 补丁后 |
|---------|--------------|---------|--------|
| 0x33084 | 0x433084 | `bnez v0,4331cc`（0x14400051） | `nop`（0x00000000） |

详见第八节「mTLS 证书校验失败根因与补丁」。

> VA → 文件偏移换算：`file_off = VA - 0x400000`（PT_LOAD 段基址 0x400000）。

---

## 二、原始数据流（已彻底厘清）

### 解密函数 [BU_App_Decrypt_cert_file @ 0x438D08](bu_app.asm#L21858)

```
system("rm -rf /tmp/cert")          // 字符串 @ 0x5DFAAC
system("mkdir -p /tmp/cert")        // 字符串 @ 0x5DFAC0
438ad4(输入=/config/cert/ca_cert.pem,  输出=/tmp/cert/ca_cert.pem,  key)
438ad4(输入=/config/cert/cam_cert.pem, 输出=/tmp/cert/cam_cert.pem, key)
438ad4(输入=/config/cert/cam_key.pem,  输出=/tmp/cert/cam_key.pem, key)
```

### 解密子函数 [438AD4](bu_app.asm#L21716)

签名：`int 438ad4(char* in, char* out, char* key)`

- `a0` = 输入文件（读，加密证书）
- `a1` = 输出文件（写，解密后明文）
- `a2` = 密钥

流程：`fopen(in,"rb")` → `fread` → 解密 → `fopen(out,"wb")` → `fwrite` → 返回 0/错误码。

### 字符串双角色（关键发现）

rodata 中的 3 个字符串 `/tmp/cert/*.pem`（`0x5DF5AC/0x5DF5C4/0x5DF5DC`）**同时扮演两个角色**：

1. **解密输出路径**：`438ad4` 的第二个参数（明文写入目标）；
2. **SSL 加载路径源**：`0x436C00` 通过 `strncpy` 复制进主配置结构，供 SSL 服务读取。

这正是「替换这 3 处即可统一让所有 SSL 服务改读 `/config/a`」的成立基础。

---

## 三、证书路径传播机制（补丁成立依据）

[默认配置初始化 @ 0x436C00](bu_app.asm#L19743) 将 rodata 中 3 个证书路径字符串复制进主配置结构，并写入多个指针：

```
strncpy(s0+1108, 0x5DF5AC, 128)   // ca_cert.pem
strncpy(s0+1236, 0x5DF5C4, 128)   // cam_cert.pem
strncpy(s0+1364, 0x5DF5DC, 128)   // cam_key.pem
strncpy(s0+336,  s0+1108, 128)
strncpy(s0+464,  s0+1236, 128)
strncpy(s0+592,  s0+1364, 128)

sw s0+1108, 832(s0)    // 6000 端口 CA 证书路径指针
sw s0+1236, 836(s0)    // 6000 端口服务器证书路径指针
sw s0+1364, 840(s0)    // 6000 端口私钥路径指针
sw s0+1108, 892(s0)    // 5001 端口 CA 证书路径指针
sw s0+1236, 896(s0)    // 5001 端口服务器证书路径指针
sw s0+1364, 900(s0)    // 5001 端口私钥路径指针
```

### 调用链

```
main @ 0x423CF4
  └─ 0x42403C  jal 437844        // 配置初始化（参数 = 主结构 s0 = 0x669118）
       └─ 437844 内部最多调用 3 次 436C00（依据配置文件读取结果）
```

---

## 四、四个端口的精确映射

主配置结构基址 `s0 = 0x669118`（`0x670000 - 28392`）。

| 端口 | 创建函数 | 配置块 | SSL 标志 | verify 模式 | 证书路径指针 |
|------|---------|--------|---------|------------|-------------|
| 6000 | 432ED0（TLS_server） | s0+820 | s0+824 = 1 | s0+828 = 1 | s0+832 / 836 / 840 |
| 5001 | 4337DC（TLS_client） | s0+848 | s0+884 = 1 | s0+888 = 1 | s0+892 / 896 / 900 |
| 554  | 42E388（RTSP）      | —       | —       | —          | — |
| 8090 | 43BDEC（前置 434B88） | —     | —       | —          | — |

### main 中的服务创建调用序列（0x424AD0 之后）

```
0x424AD0  jal 438D08           // 解密（补丁后 li v0,0）
0x424B08  jal 432ED0           // 创建 6000 端口（a1 = s0+820 = 0x66944C）
0x424B34  jal 4337DC           // 创建 5001 端口（a1 = s0+848 = 0x669468）
0x424B70  jal 42E388           // 创建 554 端口（RTSP）
0x424BA0  jal 434B88           // 8090 前置
0x424BBC  检查 s0+1972 标志
0x424BC8  jal 43BDEC           // 创建 8090 端口
```

---

## 五、失败原因定位（核心结论）

### 6000 端口 [432ED0](bu_app.asm#L15832) 执行顺序

```
socket → setsockopt → bind → listen → SSL 初始化 → pthread_create
```

SSL 初始化环节：

```
TLS_server_method
SSL_CTX_new
SSL_CTX_set_verify(ctx, 3)                       // verify 模式 = 1
SSL_CTX_load_verify_locations(ctx, CA, NULL)     // 失败 → 433210
SSL_CTX_use_certificate_file(ctx, cert, 1)       // 失败 → 433228
SSL_CTX_use_PrivateKey_file(ctx, key, 1)         // 失败 → 433240
SSL_CTX_check_private_key(ctx)                   // 失败 → 43311C
```

**关键点**：上述任意一步失败（返回 ≤0），都会跳转至 `43311C` 执行清理（`432DAC`）并关闭 socket，返回 `-1`。

> 这就是 5001/6000 端口在 netstat 中**完全消失**的直接原因——
> **不是 bind/listen 失败，而是 SSL 阶段失败后主动 close 了 socket**。

### 5001 端口 [4337DC](bu_app.asm#L16411)

逻辑与 6000 类似（使用 `TLS_client_method`），SSL 标志 = s0+884 = 1，同样走 mTLS 初始化。

### 554 / 8090 端口

能正常监听，说明**它们不走这段 mTLS 初始化**（SSL 标志为 0，或加载逻辑不同）。

---

## 六、SSL 阶段失败原因（已解决）

> 早期疑点已全部厘清：证书路径替换 + 证书部署后，5001/6000 端口可正常创建，
> 但随后在 **握手阶段** 出现新的报错，详见第八节。原「待解决疑点」已闭环：

1. **554（42E388）与 8090（43BDEC）**：为 RTSP/HTTP 服务，SSL 标志为 0（或走不同的加载逻辑），不依赖 mTLS 路径，因此始终能正常监听。
2. **6000/5001 的 SSL 卡点**：并非证书加载失败，而是**客户端证书校验**环节失败——异常设备系统时间停留在 1970 年，早于客户端证书生效时间，OpenSSL 判定 "certificate not yet valid"。

---

## 七、关键地址速查表

| 地址 (VA) | 含义 |
|-----------|------|
| 0x423CF4 | main 入口 |
| 0x424AD0 | 解密调用点 1（main 启动） |
| 0x42D8E4 | 解密调用点 2（网络主循环） |
| 0x438D08 | BU_App_Decrypt_cert_file（解密函数） |
| 0x438AD4 | 解密子函数（单文件解密） |
| 0x436C00 | 默认配置初始化（证书路径 strncpy） |
| 0x437844 | 配置初始化调用者（调用 436C00） |
| 0x432ED0 | 通用 TLS 服务创建器（6000 端口） |
| 0x433084 | mTLS 校验分支 `bnez v0,4331cc`（补丁 4，已置 nop） |
| 0x4331CC | mTLS 分支：`SSL_CTX_set_verify(ctx,3)`（双向认证） |
| 0x431F60 | TLS 监听线程 `rtsp_listen_thread`（SSL_accept / "TLS handshake failed"） |
| 0x4337DC | TLS_client 服务创建器（5001 端口） |
| 0x42E388 | RTSP 服务创建器（554 端口） |
| 0x43BDEC | 8090 端口创建器 |
| 0x65FD20 | `SSL_CTX_set_verify@plt` |
| 0x65FBA0 | `SSL_CTX_load_verify_locations@plt` |
| 0x65F890 | `SSL_CTX_use_certificate_file@plt` |
| 0x65F870 | `SSL_CTX_use_PrivateKey_file@plt` |
| 0x65F050 | `pthread_create@plt` |
| 0x5DF5AC | `/config/a/ca_cert.pem`（补丁后） |
| 0x5DF5C4 | `/config/a/cam_cert.pem`（补丁后） |
| 0x5DF5DC | `/config/a/cam_key.pem`（补丁后） |
| 0x5DFAAC | `rm -rf /tmp/cert` |
| 0x5DFAC0 | `mkdir -p /tmp/cert` |
| 0x5DFAD4 | `/config/cert/ca_cert.pem`（加密源） |
| 0x5DFB18 | `/config/cert/cam_cert.pem`（加密源） |
| 0x5DFB34 | `/config/cert/cam_key.pem`（加密源） |

---

## 八、mTLS 证书校验失败根因与补丁（`1417C086`）

### 8.1 问题现象

异常设备启动后，RTSP 监听线程在 TLS 握手阶段反复失败：

```
[INFO]  rtsp_listen_thread: accept client(192.168.10.201:45058)
[ERROR] rtsp_listen_thread TLS handshake failed:
        error:1417C086:SSL routines:tls_process_client_certificate:certificate verify failed
```

正常设备无此报错。

### 8.2 根因链条

1. **异常设备 RTC 时钟初始化失败**：启动日志存在 `settimeofday failed`，系统时间停留在内核默认值 **1970-01-01**（正常设备无此错误、时间正常）。
2. **RTSP TLS 服务端开启双向认证（mTLS）**：[432ED0](bu_app.asm#L15832) 创建 TLS 服务端，内部 `SSL_CTX_set_verify(ctx, 3)`（`SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT`），强制要求并校验客户端证书。
3. **客户端证书未生效**：解密出的客户端证书 `notBefore = 2025-10-28`，而系统时间是 1970 年，OpenSSL 校验客户端证书时直接判定 **"certificate not yet valid"**。
4. **错误码对应**：`1417C086` → `tls_process_client_certificate:certificate verify failed`，与设备日志完全匹配。

> 用 `openssl verify -attime` 模拟系统时间早于 2025-10-28 时校验客户端证书，可复现同一失败。

### 8.3 关键分支反汇编（补丁点）

[432ED0](bu_app.asm#L15832) 内 `SSL_CTX_set_verify` 前的分支：

```
433080:  lw    v0,8(s0)          ; v0 = verify_enable（配置结构体 +8 字段）
433084:  bnez  v0,4331cc         ; !=0 -> 双向认证分支（校验客户端证书）
433088:  move  a2,zero           ; 延迟槽
43308c:  jal   SSL_CTX_set_verify
433090:  move  a1,zero           ; a1=0 -> SSL_VERIFY_NONE（不校验客户端证书）
...
4331cc:  jal   SSL_CTX_set_verify
4331d0:  li    a1,3              ; a1=3 -> 双向认证（问题所在）
4331d4:  b     433098            ; 继续 load_verify_locations
```

### 8.4 补丁方案

将 `433084` 的 `bnez v0,4331cc`（`0x14400051`）替换为 `nop`（`0x00000000`），
强制恒走 `SSL_VERIFY_NONE` 分支，服务端不再要求/校验客户端证书，绕过 `1417C086`。

补丁后：

```
433080:  lw    v0,8(s0)
433084:  nop                       ← 原 bnez 已替换
433088:  move  a2,zero
43308c:  jal   SSL_CTX_set_verify
433090:  move  a1,zero             ← SSL_VERIFY_NONE
```

> 注意：即使走 `SSL_VERIFY_NONE`，后续仍会执行 `SSL_CTX_load_verify_locations`
> 加载 CA（无害），且服务端自身的证书/私钥加载逻辑（`use_certificate_file` /
> `use_PrivateKey_file`）不受影响，客户端侧仍可正常校验服务端证书。

### 8.5 补丁覆盖范围

`432ED0` 是唯一的 TLS 服务端创建函数，共 4 个调用点，全部共享同一监听线程
[0x431F60](bu_app.asm)（即日志中的 `rtsp_listen_thread`）：

| 调用点 | 所属函数 | 配置来源 |
|--------|---------|---------|
| 0x424B08 | main 启动流程 | 静态配置 |
| 0x42D918 | bu_pair_thread | s0+820（端口 6000） |
| 0x42DA6C | bu_pair_thread | s0+820（端口 6000） |
| 0x43BC10 | 周期处理函数 | s0+820（端口 6000） |

补丁打在 `432ED0` **内部**、所有 TLS 服务端共享该分支，因此**单点修改即可覆盖全部 TLS 端口**。
日志中 `nl_rtspServer2_open: port(:554)` 是 RTSP 库自身的**非 TLS** 服务器，与本次校验失败无关。

### 8.6 验证结果

补丁脚本 `patch_bu_app.py` 运行后，交叉工具链反汇编校验输出：

```
433080:  8e020008    lw      v0,8(s0)
433084:  00000000    nop
433088:  00003025    move    a2,zero
43308c:  0c197f48    jal     65fd20 <SSL_CTX_set_verify@plt>
433090:  00002825    move    a1,zero
```

烧录 `bu_app.bin_patched` 后，设备可正常建立 RTSP 连接、拉流正常，`TLS handshake failed` 报错消失。

### 8.7 可选的根因修复方向（当前为绕过方案）

当前补丁是「关闭服务端对客户端证书的校验」，属**绕过**而非根修。若要彻底解决：

1. **修复 RTC 时钟**：排查 `settimeofday failed` 根因（异常设备 efuse trim=0 → RTC 初始化失败），让系统时间落在证书有效期内。
2. **NTP 对时兜底**：在 TLS 服务端启动前先做一次 NTP 对时，同样可规避「证书未生效」问题，且无需改动 mTLS 校验逻辑。