

## BU端播放音频
```
$ python3 trigger_talkback.py
response: word0=0x0000 type=11 len=147 crc=0x5422
body: {"enable":1,"volume":30,"port":12345,"codec":0,"samplerate":16000,"frame_len":640,"code":0,"reason":""}

$ python3 upload_talkback.py --tone --duration 3 --fast
connected, sending 75 G.711 ulaw frames (640 bytes each) ...
done, 75 frames in 0.00s
```

## 设置BU端的音量
```
python3 trigger_talkback.py --json '{"enable":1,"codec":0,"samplerate":16000,"frame_len":640}'
PIXI frame: type=11 len=75 crc=0xfb4a
connecting to 192.168.172.1:6000 (mTLS) ...
trigger_talkback.py:65: DeprecationWarning: ssl.TLSVersion.TLSv1 is deprecated
  ctx.minimum_version = ssl.TLSVersion.TLSv1
connected, tls version: TLSv1.3, cipher: ('TLS_AES_256_GCM_SHA384', 'TLSv1.3', 256)
sending PIXI frame ...
response: word0=0x0000 type=11 len=147 reserved=0x00000000 crc=0x5422
body: {
        "enable":       1,
        "volume":       30,
        "port": 12345,
        "codec":        0,
        "samplerate":   16000,
        "frame_len":    640,
        "code": 0,
        "reason":       ""
}


python3 trigger_talkback.py --json '{"enable":1,"codec":0,"samplerate":16000,"frame_len":640,"volume":60}'
PIXI frame: type=11 len=87 crc=0x78e8
connecting to 192.168.172.1:6000 (mTLS) ...
trigger_talkback.py:65: DeprecationWarning: ssl.TLSVersion.TLSv1 is deprecated
  ctx.minimum_version = ssl.TLSVersion.TLSv1
connected, tls version: TLSv1.3, cipher: ('TLS_AES_256_GCM_SHA384', 'TLSv1.3', 256)
sending PIXI frame ...
response: word0=0x0000 type=11 len=147 reserved=0x00000000 crc=0xc3f8
body: {
        "enable":       1,
        "volume":       60,
        "port": 12345,
        "codec":        0,
        "samplerate":   16000,
        "frame_len":    640,
        "code": 0,
        "reason":       ""
}
```
## 任务
- 请在页面中新增音量 + - 的控制，音量增益范围是 -30 到 +60
- 请在页面中新增对讲的控件，点击控件后开启对讲，再点击关闭对讲。
- 对讲功能开启后，web页面需要把设备的录音流传递给后端，最终传递给BU端播放