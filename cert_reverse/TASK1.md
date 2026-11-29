## 一、硬件开发环境
- 君正T32 IPC摄像头
- SPI NAND 型号：F35SQA001G 
- SPI NAND ID : 0xcd71 

## 二、交叉编译工具链
- 交叉工具链路径： /home/xialixin/ingenic-ipc-t32/toolchain/r3.3.7-glibc-mxu2-cve2
- 交叉工具链前缀： mips-linux-uclibc-gnu-

## 三、bu_app.bin 运行逻辑
```
bu_app.bin 会先从/config/cert 中读取加密的证书文件，然后解密，如果解密成功则: 
1.保存到/tmp/cert 中 等客户端使用ssl连接过来的时候进行认证
2.创建5001  554  6000  8090 服务端口, 其中6000是控制端口 8090是升级服务端口 554是视频流服务端口
如果解密失败，则只创建 554  8090 服务端口
```
### 3.1 bu_app.bin 正常运行所创建的端口
```
Proto Recv-Q Send-Q Local Address           Foreign Address         State
tcp        0      0 0.0.0.0:5001            0.0.0.0:*               LISTEN
tcp        0      0 0.0.0.0:554             0.0.0.0:*               LISTEN
tcp        0      0 0.0.0.0:6000            0.0.0.0:*               LISTEN
tcp        0      0 0.0.0.0:8090            0.0.0.0:*               LISTEN
```
### 3.2 bu_app.bin 非正常运行所创建的端口
```
Active Internet connections (only servers)
Proto Recv-Q Send-Q Local Address           Foreign Address         State
tcp        0      0 0.0.0.0:554             0.0.0.0:*               LISTEN
tcp        0      0 0.0.0.0:8090            0.0.0.0:*               LISTEN
```
## 四、参考分析笔记和脚本
- 参考分析笔记：./RTSP_逆向获取记录.md ./TALK_逆向获取记录.md
- 参考分析脚本：./stream_server.py  ./trigger_talkback.py


## 五、任务——给bu_app.bin 打补丁以实现以下功能
- 1. 明文证书验证路径由 /tmp/cert 改为 /config/a 
- 2. bu_app.bin 启动之后跳过证书/config/cert的解密，直接进入正常流程创建 5001  554  6000  8090 服务端口
- 3. 客户端使用ssl连接bu_app.bin的时候，直接从/config/a 中读取证书进行认证
- 4. rtsp 拉流也直接从/config/a 中读取证书进行认证





