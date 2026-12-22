#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <getopt.h>
#include <time.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/pem.h>

/* 默认参数（可通过命令行选项覆盖） */
#define DEFAULT_HTTP_PORT 8080

static char g_rtsp_host[64] = "192.168.172.1";
static int  g_rtsp_port       = 554;
static char g_base_url[64]   = "rtsp://192.168.172.1:554/ch0";
static char g_ffmpeg[64]     = "/usr/bin/ffmpeg";
/* HTTP 服务 BASE_URL（路径前缀，用于 nginx 反向代理），默认无前缀 */
static char g_http_base[64]  = "";

/* 设备端证书路径（rtsps 客户端认证用），已存在于 /etc/cert/ 下。
 * PC 验证时可用 --cert-dir 指向本地 config/plain_cert 目录，避免依赖 root。 */
static char g_cert_dir[128]  = "/etc/cert";
static char g_ca_file[128]   = "/etc/cert/ca_cert.pem";
static char g_cert_file[128] = "/etc/cert/cam_cert.pem";
static char g_key_file[128]  = "/etc/cert/cam_key.pem";

/* MP4 box 四字符码（大端序，与字节流中的 'moov'/'mdat' 等对应） */
#define FOURCC(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | \
     ((uint32_t)(c) << 8) | (uint32_t)(d))

/* 编译期内嵌资源（由 Makefile 中的 ld -r -b binary 生成） */
extern const unsigned char _binary_index_html_start[];
extern const unsigned char _binary_index_html_end[];

extern const unsigned char _binary_config_plain_cert_ca_cert_pem_start[];
extern const unsigned char _binary_config_plain_cert_ca_cert_pem_end[];
extern const unsigned char _binary_config_plain_cert_cam_cert_pem_start[];
extern const unsigned char _binary_config_plain_cert_cam_cert_pem_end[];
extern const unsigned char _binary_config_plain_cert_cam_key_pem_start[];
extern const unsigned char _binary_config_plain_cert_cam_key_pem_end[];

static volatile sig_atomic_t running = 1;
static int g_listen_fd = -1;

static pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  state_cond  = PTHREAD_COND_INITIALIZER;
/* fMP4 输出缓冲：init 段（ftyp+moov）与最新一个媒体分片（moof+mdat） */
static unsigned char *g_init = NULL;
static size_t          g_init_len = 0;
static unsigned char *g_segment = NULL;
static size_t          g_segment_len = 0;
static uint64_t        g_seg_seq = 0;

/* 客户端并发数限制（先来先断：新连接挤掉最旧的连接） */
static int g_max_clients = 3;
static int *g_client_fds = NULL;
static int g_client_count = 0;
static pthread_mutex_t client_mutex = PTHREAD_MUTEX_INITIALIZER;

/* 对讲（talkback）与音量控制 */
#define TALKBACK_CFG_PORT   6000     /* BU 配置服务端口（PIXI 帧，mTLS） */
#define TALKBACK_AUDIO_PORT 12345    /* BU 对讲音频上行端口（mTLS） */
#define TALKBACK_SSRC       0x54414C4BUL
#define G711_FRAME_BYTES    640      /* 640 samples = 40ms @ 16kHz */
#define G711_PT_PCMU        0        /* G.711 µ-law RTP payload type */

static int g_volume = 30;                 /* 音量增益，范围 -30..60 */
static int g_talkback_enabled = 0;
static int g_tb_audio_port = TALKBACK_AUDIO_PORT;
static SSL *g_tb_audio_ssl = NULL;        /* 音频上行 mTLS 连接 */
static int  g_tb_audio_fd = -1;
static unsigned short g_tb_seq = 0;
static unsigned int   g_tb_ts = 0;
static unsigned char  g_g711_buf[2048];   /* 待分帧的 µ-law 字节 */
static size_t         g_g711_len = 0;
static pthread_mutex_t talkback_mutex = PTHREAD_MUTEX_INITIALIZER;
static SSL_CTX *g_talkback_ctx = NULL;    /* 对讲/配置服务 mTLS 上下文 */
static pthread_mutex_t g_tb_cfg_mutex = PTHREAD_MUTEX_INITIALIZER;
static time_t g_tb_last_reconnect = 0;    /* 上次自动重连时间，用于节流 */

/* ------------------------------------------------------------------ */
/* growable byte buffer                                                */
/* ------------------------------------------------------------------ */
typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
} buf_t;

static int buf_append(buf_t *b, const unsigned char *p, size_t n) {
    if (n == 0)
        return 0;
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        while (nc < b->len + n)
            nc *= 2;
        unsigned char *nd = realloc(b->data, nc);
        if (!nd)
            return -1;
        b->data = nd;
        b->cap = nc;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
    return 0;
}

static void buf_free(buf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

/* ------------------------------------------------------------------ */
/* RTSP over TLS（仅保留证书加载工具，供对讲 mTLS 复用）                */
/* ------------------------------------------------------------------ */
/* 从内嵌的 PEM 字节加载证书链（等价于 SSL_CTX_use_certificate_chain_file） */
static int use_cert_chain_mem(SSL_CTX *ctx, const unsigned char *p, size_t len) {
    BIO *bio = BIO_new_mem_buf(p, (int)len);
    if (!bio)
        return 0;

    X509 *cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    if (!cert) {
        BIO_free(bio);
        return 0;
    }
    if (SSL_CTX_use_certificate(ctx, cert) != 1) {
        X509_free(cert);
        BIO_free(bio);
        return 0;
    }
    X509_free(cert);

    /* 证书链中剩余的中间证书 */
    while ((cert = PEM_read_bio_X509(bio, NULL, NULL, NULL)) != NULL) {
        if (SSL_CTX_add1_chain_cert(ctx, cert) != 1) {
            X509_free(cert);
            BIO_free(bio);
            return 0;
        }
        X509_free(cert);
    }
    BIO_free(bio);
    return 1;
}

/* 从内嵌的 PEM 字节加载私钥（等价于 SSL_CTX_use_PrivateKey_file） */
static int use_privkey_mem(SSL_CTX *ctx, const unsigned char *p, size_t len) {
    BIO *bio = BIO_new_mem_buf(p, (int)len);
    if (!bio)
        return 0;

    EVP_PKEY *pkey = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!pkey)
        return 0;

    int ok = SSL_CTX_use_PrivateKey(ctx, pkey);
    EVP_PKEY_free(pkey);
    return ok == 1;
}

/* ------------------------------------------------------------------ */
/* ffmpeg subprocess                                                   */
/* ------------------------------------------------------------------ */
typedef struct {
    pid_t pid;
    int   out_fd;  /* parent reads fMP4 <- child stdout */
} proc_t;

/* 根据 g_base_url 生成 rtsps:// URL（仅替换 scheme，保留路径） */
static void build_rtsps_url(char *out, size_t n) {
    const char *u = g_base_url;
    const char *scheme = strstr(u, "://");
    if (scheme)
        snprintf(out, n, "rtsps://%s", scheme + 3);
    else
        snprintf(out, n, "rtsps://%s:%d/ch0", g_rtsp_host, g_rtsp_port);
}

static int start_ffmpeg(proc_t *pr) {
    int outpipe[2];
    if (pipe(outpipe) != 0)
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(outpipe[0]); close(outpipe[1]);
        return -1;
    }

    if (pid == 0) {
        dup2(outpipe[1], 1);
        close(outpipe[0]); close(outpipe[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) {
            dup2(dn, 2);
            close(dn);
        }

        char url[256];
        build_rtsps_url(url, sizeof url);

        /* H264 纯封包 + DVI4(ADPCM) -> AAC 转码，输出流式 fMP4 到 stdout */
        char *argv[] = {
            g_ffmpeg,
            "-hide_banner", "-y", "-loglevel", "error",
            "-rtsp_transport", "tcp",
            "-timeout", "8000000",
            "-tls_verify", "0",
            "-ca_file", g_ca_file,
            "-cert_file", g_cert_file,
            "-key_file", g_key_file,
            "-i", url,
            "-map", "0:v:0", "-map", "0:a:0",
            "-c:v", "copy",
            "-c:a", "aac", "-b:a", "96k", "-ar", "16000", "-ac", "1",
            "-f", "mp4",
            "-movflags", "frag_keyframe+delay_moov+default_base_moof+omit_tfhd_offset",
            "pipe:1",
            NULL
        };
        execv(g_ffmpeg, argv);
        _exit(127);
    }

    close(outpipe[1]);
    pr->pid    = pid;
    pr->out_fd = outpipe[0];
    return 0;
}

/* ------------------------------------------------------------------ */
/* fMP4 reader thread                                                  */
/* ------------------------------------------------------------------ */
/* 解析 MP4 box 头。返回头部字节数；0 表示数据不足；-1 表示非法。 */
static int mp4_box_header(const unsigned char *p, size_t avail,
                          uint64_t *size_out, uint32_t *type_out) {
    if (avail < 8)
        return 0;
    uint64_t size = ((uint64_t)p[0] << 24) | ((uint64_t)p[1] << 16) |
                    ((uint64_t)p[2] << 8) | (uint64_t)p[3];
    uint32_t type = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) |
                    ((uint32_t)p[6] << 8) | (uint32_t)p[7];
    int hdr = 8;
    if (size == 1) {
        if (avail < 16)
            return 0;
        size = ((uint64_t)p[8] << 56) | ((uint64_t)p[9] << 48) |
               ((uint64_t)p[10] << 40) | ((uint64_t)p[11] << 32) |
               ((uint64_t)p[12] << 24) | ((uint64_t)p[13] << 16) |
               ((uint64_t)p[14] << 8) | (uint64_t)p[15];
        hdr = 16;
    } else if (size == 0) {
        size = avail; /* 到流末尾 */
    }
    if (size < (uint64_t)hdr)
        return -1;
    *size_out = size;
    *type_out = type;
    return hdr;
}

static void *fmp4_reader(void *arg) {
    int fd = (int)(intptr_t)arg;
    buf_t buf = { 0, 0, 0 };
    buf_t init = { 0, 0, 0 };   /* ftyp + moov */
    buf_t frag = { 0, 0, 0 };   /* moof + mdat */
    unsigned char chunk[65536];
    int init_done = 0;

    while (running) {
        ssize_t n = read(fd, chunk, sizeof chunk);
        if (n <= 0)
            break;
        buf_append(&buf, chunk, (size_t)n);

        while (buf.len > 0) {
            uint64_t bsize;
            uint32_t btype;
            int hdr = mp4_box_header(buf.data, buf.len, &bsize, &btype);
            if (hdr <= 0)
                break;
            if ((uint64_t)buf.len < bsize)
                break; /* 整个 box 尚未收全 */

            if (!init_done) {
                buf_append(&init, buf.data, (size_t)bsize);
                if (btype == FOURCC('m', 'o', 'o', 'v')) {
                    init_done = 1;
                    pthread_mutex_lock(&state_mutex);
                    free(g_init);
                    g_init = init.data;
                    g_init_len = init.len;
                    init.data = NULL;
                    init.len = init.cap = 0;
                    pthread_cond_broadcast(&state_cond);
                    pthread_mutex_unlock(&state_mutex);
                }
            } else {
                buf_append(&frag, buf.data, (size_t)bsize);
                /* 一个媒体分片以 mdat 结尾（前面可能是 styp/sidx/moof） */
                if (btype == FOURCC('m', 'd', 'a', 't')) {
                    pthread_mutex_lock(&state_mutex);
                    free(g_segment);
                    g_segment = frag.data;
                    g_segment_len = frag.len;
                    g_seg_seq++;
                    frag.data = NULL;
                    frag.len = frag.cap = 0;
                    pthread_cond_broadcast(&state_cond);
                    pthread_mutex_unlock(&state_mutex);
                }
            }

            memmove(buf.data, buf.data + bsize, buf.len - bsize);
            buf.len -= (size_t)bsize;
        }
    }

    buf_free(&buf);
    buf_free(&init);
    buf_free(&frag);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* stream worker thread                                                */
/* ------------------------------------------------------------------ */
static void *stream_worker(void *arg) {
    (void)arg;

    while (running) {
        proc_t pr;
        memset(&pr, 0, sizeof pr);
        pr.out_fd = -1;
        pthread_t reader;
        int reader_started = 0;

        if (start_ffmpeg(&pr) != 0) {
            if (running) {
                printf("[!] ffmpeg 启动失败\n");
                printf("[*] 3s 后重连...\n");
                sleep(3);
            }
            continue;
        }

        printf("[*] ffmpeg 已启动 (rtsps 直连 -> fMP4 输出)\n");

        if (pthread_create(&reader, NULL, fmp4_reader, (void *)(intptr_t)pr.out_fd) != 0) {
            printf("[!] 读取线程创建失败\n");
        } else {
            reader_started = 1;
        }

        if (reader_started)
            pthread_join(reader, NULL);

        if (pr.pid > 0) {
            /* 读取线程退出后确保 ffmpeg 子进程结束（SIGTERM 对已退出进程无害） */
            kill(pr.pid, SIGTERM);
            waitpid(pr.pid, NULL, 0);
        }
        if (pr.out_fd >= 0)
            close(pr.out_fd);

        if (running) {
            printf("[*] 3s 后重连...\n");
            sleep(3);
        }
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* HTTP helpers                                                        */
/* ------------------------------------------------------------------ */
static int send_all(int fd, const void *data, size_t len) {
    const char *p = data;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0)
            return 0;
        p += n;
        len -= (size_t)n;
    }
    return 1;
}

static void send_line(int fd, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0)
        send_all(fd, buf, (size_t)n);
}

static void hdr(int fd, const char *name, const char *val) {
    send_line(fd, "%s: %s\r\n", name, val);
}

static int header_has_value(const char *req, const char *name, const char *val) {
    const char *p = req;
    size_t nlen = strlen(name);
    size_t vlen = strlen(val);
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        if (!eol)
            break;
        size_t linelen = (size_t)(eol - p);
        if (linelen == 0)
            break; /* end of headers */
        if (linelen > nlen && strncasecmp(p, name, nlen) == 0) {
            const char *v = p + nlen;
            while (*v == ' ' || *v == '\t')
                v++;
            if (strncasecmp(v, val, vlen) == 0)
                return 1;
        }
        p = eol + 2;
    }
    return 0;
}

/* 归一化分片(moof)中的 tfdt 时间戳：每个 track 的第一个分片时间戳作为基准归零，
 * 后续分片减去相同基准，使每个客户端看到的时间线都从 0 开始。
 * 避免长时间运行后 ffmpeg 的 PTS 累积过大，导致 MSE 播放器无法从 0 推进
 * currentTime 而黑屏。base1 对应 track_id==1（视频），base2 对应 track_id==2（音频）。 */
static void normalize_segment_tfdt(unsigned char *seg, size_t len,
                                   uint64_t *base1, uint64_t *base2) {
    size_t off = 0;
    while (off + 8 <= len) {
        uint64_t bsize;
        uint32_t btype;
        int hdr = mp4_box_header(seg + off, len - off, &bsize, &btype);
        if (hdr <= 0 || (uint64_t)(len - off) < bsize)
            break;
        if (btype == FOURCC('m', 'o', 'o', 'f')) {
            size_t moff = off + (size_t)hdr;
            size_t mend = off + (size_t)bsize;
            while (moff + 8 <= mend) {
                uint64_t tsize;
                uint32_t ttype;
                int thdr = mp4_box_header(seg + moff, mend - moff, &tsize, &ttype);
                if (thdr <= 0 || (uint64_t)(mend - moff) < tsize)
                    break;
                if (ttype == FOURCC('t', 'r', 'a', 'f')) {
                    size_t toff = moff + (size_t)thdr;
                    size_t tend = moff + (size_t)tsize;
                    uint32_t track_id = 0;
                    size_t tfdt_off = 0;
                    int tfdt_ver = 0;
                    while (toff + 8 <= tend) {
                        uint64_t csize;
                        uint32_t ctype;
                        int chdr = mp4_box_header(seg + toff, tend - toff, &csize, &ctype);
                        if (chdr <= 0 || (uint64_t)(tend - toff) < csize)
                            break;
                        if (ctype == FOURCC('t', 'f', 'h', 'd')) {
                            if (csize >= 16)
                                track_id = ((uint32_t)seg[toff + 12] << 24) |
                                           ((uint32_t)seg[toff + 13] << 16) |
                                           ((uint32_t)seg[toff + 14] << 8) |
                                           (uint32_t)seg[toff + 15];
                        } else if (ctype == FOURCC('t', 'f', 'd', 't')) {
                            tfdt_off = toff;
                            tfdt_ver = seg[toff + 8];
                        }
                        toff += (size_t)csize;
                    }
                    if (track_id != 0 && tfdt_off != 0) {
                        uint64_t *base = NULL;
                        if (track_id == 1)      base = base1;
                        else if (track_id == 2) base = base2;
                        if (base) {
                            uint64_t val;
                            if (tfdt_ver == 1) {
                                val = ((uint64_t)seg[tfdt_off + 12] << 56) |
                                      ((uint64_t)seg[tfdt_off + 13] << 48) |
                                      ((uint64_t)seg[tfdt_off + 14] << 40) |
                                      ((uint64_t)seg[tfdt_off + 15] << 32) |
                                      ((uint64_t)seg[tfdt_off + 16] << 24) |
                                      ((uint64_t)seg[tfdt_off + 17] << 16) |
                                      ((uint64_t)seg[tfdt_off + 18] << 8) |
                                      (uint64_t)seg[tfdt_off + 19];
                            } else {
                                val = ((uint32_t)seg[tfdt_off + 12] << 24) |
                                      ((uint32_t)seg[tfdt_off + 13] << 16) |
                                      ((uint32_t)seg[tfdt_off + 14] << 8) |
                                      (uint32_t)seg[tfdt_off + 15];
                            }
                            if (*base == UINT64_MAX)
                                *base = val;
                            val -= *base;
                            if (tfdt_ver == 1) {
                                seg[tfdt_off + 12] = (unsigned char)(val >> 56);
                                seg[tfdt_off + 13] = (unsigned char)(val >> 48);
                                seg[tfdt_off + 14] = (unsigned char)(val >> 40);
                                seg[tfdt_off + 15] = (unsigned char)(val >> 32);
                                seg[tfdt_off + 16] = (unsigned char)(val >> 24);
                                seg[tfdt_off + 17] = (unsigned char)(val >> 16);
                                seg[tfdt_off + 18] = (unsigned char)(val >> 8);
                                seg[tfdt_off + 19] = (unsigned char)val;
                            } else {
                                seg[tfdt_off + 12] = (unsigned char)(val >> 24);
                                seg[tfdt_off + 13] = (unsigned char)(val >> 16);
                                seg[tfdt_off + 14] = (unsigned char)(val >> 8);
                                seg[tfdt_off + 15] = (unsigned char)val;
                            }
                        }
                    }
                }
                moff += (size_t)tsize;
            }
        }
        off += (size_t)bsize;
    }
}

static void stream_fmp4(int fd) {
    send_line(fd, "HTTP/1.1 200 OK\r\n");
    hdr(fd, "Content-Type", "video/mp4");
    hdr(fd, "Cache-Control", "no-cache");
    hdr(fd, "Connection", "close");
    hdr(fd, "Access-Control-Allow-Origin", "*");
    send_line(fd, "\r\n");

    int init_sent = 0;
    uint64_t last_seq = UINT64_MAX;
    uint64_t tfdt_base_video = UINT64_MAX;
    uint64_t tfdt_base_audio = UINT64_MAX;

    while (running) {
        unsigned char *seg = NULL;
        size_t slen = 0;

        pthread_mutex_lock(&state_mutex);
        if (!init_sent) {
            if (g_init && g_init_len > 0) {
                seg = malloc(g_init_len);
                if (seg) {
                    memcpy(seg, g_init, g_init_len);
                    slen = g_init_len;
                }
            }
        } else if (g_seg_seq != last_seq) {
            last_seq = g_seg_seq;
            if (g_segment) {
                seg = malloc(g_segment_len);
                if (seg) {
                    memcpy(seg, g_segment, g_segment_len);
                    slen = g_segment_len;
                }
            }
        }

        if (!seg) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 2;
            int rc = pthread_cond_timedwait(&state_cond, &state_mutex, &ts);
            pthread_mutex_unlock(&state_mutex);
            if (rc == ETIMEDOUT) {
                /* 无新分片时，检查连接是否已被对端断开 */
                char b;
                ssize_t r = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
                if (r == 0)
                    break;
            }
            continue;
        }

        pthread_mutex_unlock(&state_mutex);

        if (init_sent) {
            /* 每个客户端独立把时间线归一化到 0 起点 */
            normalize_segment_tfdt(seg, slen, &tfdt_base_video, &tfdt_base_audio);
        }

        int ok = send_all(fd, seg, slen);
        if (!init_sent) {
            init_sent = 1;
            last_seq = g_seg_seq;
        }
        free(seg);
        if (!ok)
            break;  /* 对端断开 */
    }
}

#define HTML_PAGE   _binary_index_html_start
#define HTML_LEN    ((size_t)(_binary_index_html_end - _binary_index_html_start))

static void send_json(int fd, const char *fmt, ...);

static void handle_get(int fd, const char *path, int *close_conn) {
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        send_line(fd, "HTTP/1.1 200 OK\r\n");
        hdr(fd, "Content-Type", "text/html; charset=utf-8");
        send_line(fd, "Content-Length: %zu\r\n", HTML_LEN);
        send_line(fd, "\r\n");
        send_all(fd, HTML_PAGE, HTML_LEN);
        return;
    }

    if (strcmp(path, "/stream") == 0) {
        *close_conn = 1;
        stream_fmp4(fd);
        return;
    }

    if (strcmp(path, "/api/status") == 0) {
        int vol, tb;
        pthread_mutex_lock(&talkback_mutex);
        vol = g_volume;
        tb = g_talkback_enabled;
        pthread_mutex_unlock(&talkback_mutex);
        send_json(fd, "{\"code\":0,\"volume\":%d,\"talkback\":%d}", vol, tb);
        return;
    }

    send_line(fd, "HTTP/1.1 404 Not Found\r\n");
    send_line(fd, "\r\n");
}

static void handle_head(int fd, const char *path) {
    (void)path;
    send_line(fd, "HTTP/1.1 200 OK\r\n");
    hdr(fd, "Content-Type", "text/html; charset=utf-8");
    send_line(fd, "\r\n");
}

static void send_json(int fd, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0)
        n = 0;
    if ((size_t)n >= sizeof buf)
        n = (int)sizeof buf - 1;

    send_line(fd, "HTTP/1.1 200 OK\r\n");
    hdr(fd, "Content-Type", "application/json; charset=utf-8");
    send_line(fd, "Content-Length: %d\r\n", n);
    send_line(fd, "\r\n");
    if (n > 0)
        send_all(fd, buf, (size_t)n);
}

/* 前向声明：对讲相关函数定义在后方 */
static int json_get_int(const char *json, const char *key);
static int talkback_set_enabled(int enable);
static int talkback_set_volume(int vol);
static int talkback_send_pcm(const unsigned char *pcm, size_t len);

static void handle_post(int fd, const char *path, const char *body,
                        size_t body_len) {
    (void)body_len;

    if (strcmp(path, "/api/volume") == 0) {
        int v = json_get_int(body, "volume");
        if (v < -30 || v > 60) {
            send_json(fd, "{\"code\":-1,\"reason\":\"volume out of range\"}");
            return;
        }
        int ok = talkback_set_volume(v);
        send_json(fd, "{\"code\":%d,\"volume\":%d}",
                  ok ? 0 : -1, g_volume);
        return;
    }

    if (strcmp(path, "/api/talkback") == 0) {
        int en = json_get_int(body, "enable");
        if (en != 0 && en != 1) {
            send_json(fd, "{\"code\":-1,\"reason\":\"enable must be 0 or 1\"}");
            return;
        }
        int ok = talkback_set_enabled(en);
        send_json(fd, "{\"code\":%d,\"talkback\":%d,\"volume\":%d}",
                  ok ? 0 : -1, g_talkback_enabled, g_volume);
        return;
    }

    if (strcmp(path, "/api/audio") == 0) {
        int ok = talkback_send_pcm((const unsigned char *)body, body_len);
        send_json(fd, "{\"code\":%d}", ok ? 0 : -1);
        return;
    }

    send_line(fd, "HTTP/1.1 404 Not Found\r\n");
    send_line(fd, "\r\n");
}

static int http_read_request(int fd, char *buf, size_t bufsz) {
    size_t len = 0;
    while (len < bufsz - 1) {
        ssize_t n = read(fd, buf + len, bufsz - 1 - len);
        if (n <= 0)
            return -1;
        len += (size_t)n;
        buf[len] = '\0';
        if (memmem(buf, len, "\r\n\r\n", 4))
            return (int)len;
    }
    return -1;
}

/* 从请求头中解析 Content-Length，无此头返回 -1 */
static long http_content_length(const char *req) {
    const char *p = strcasestr(req, "Content-Length:");
    if (!p)
        return -1;
    p += strlen("Content-Length:");
    while (*p == ' ' || *p == '\t')
        p++;
    return atol(p);
}

/* 将用户配置的 HTTP BASE_URL 规范化为以 '/' 开头、不以 '/' 结尾的形式 */
static void http_base_normalize(void) {
    size_t len = strlen(g_http_base);
    if (len == 0)
        return;
    if (g_http_base[0] != '/') {
        memmove(g_http_base + 1, g_http_base, len + 1);
        g_http_base[0] = '/';
        len++;
    }
    while (len > 1 && g_http_base[len - 1] == '/') {
        g_http_base[len - 1] = '\0';
        len--;
    }
}

/* 去掉请求路径中的 HTTP BASE_URL 前缀，返回剩余路径（用于路由匹配） */
static const char *strip_http_base(const char *path) {
    size_t blen = strlen(g_http_base);
    if (blen == 0)
        return path;
    if (strncmp(path, g_http_base, blen) != 0)
        return path;
    if (path[blen] == '\0')
        return "/";
    if (path[blen] == '/')
        return path + blen;
    return path; /* 前缀边界不匹配（如 /baseXYZ），保持原样 -> 404 */
}

/* ------------------------------------------------------------------ */
/* 客户端连接数管理                                                    */
/* ------------------------------------------------------------------ */
/* 登记一个新客户端。若已达上限，则 shutdown 最旧的连接将其踢除。
   注意：这里只 shutdown 不 close，避免 fd 号被复用；由被踢客户端线程
   自行检测失败后关闭并注销。 */
static void client_register(int fd) {
    pthread_mutex_lock(&client_mutex);
    if (g_client_count >= g_max_clients && g_client_count > 0) {
        int oldest = g_client_fds[0];
        shutdown(oldest, SHUT_RDWR);
        memmove(&g_client_fds[0], &g_client_fds[1],
                (size_t)(g_client_count - 1) * sizeof(int));
        g_client_count--;
        printf("[*] 客户端数已达上限(%d)，已断开最旧连接\n", g_max_clients);
    }
    g_client_fds[g_client_count++] = fd;
    pthread_mutex_unlock(&client_mutex);
}

/* 注销客户端。fd 可能已被 client_register 踢除，因此查找失败时静默忽略。 */
static void client_deregister(int fd) {
    if (!g_client_fds)
        return;
    pthread_mutex_lock(&client_mutex);
    for (int i = 0; i < g_client_count; i++) {
        if (g_client_fds[i] == fd) {
            memmove(&g_client_fds[i], &g_client_fds[i + 1],
                    (size_t)(g_client_count - i - 1) * sizeof(int));
            g_client_count--;
            break;
        }
    }
    pthread_mutex_unlock(&client_mutex);
}

/* ------------------------------------------------------------------ */
/* 对讲（talkback）：PIXI 配置帧 + G.711 音频上行                        */
/* ------------------------------------------------------------------ */

/* CRC16-IBM（poly 0xa001, init 0xffff），与 trigger_talkback.py 一致 */
static unsigned short crc16_frame(const unsigned char *data, size_t len) {
    unsigned short crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 1)
                crc = (unsigned short)((crc >> 1) ^ 0xA001);
            else
                crc >>= 1;
        }
    }
    return crc;
}

/* 构造 PIXI 帧：[0..3]"PIXI" [4..5]word0 [6..7]type [8..11]len
   [12..15]reserved [16..]body [len-2..len-1]CRC16 */
static unsigned char *build_pixi_frame(unsigned short type,
                                       const unsigned char *body, size_t body_len,
                                       size_t *out_len) {
    size_t total = 16 + body_len + 2;
    unsigned char *frame = malloc(total);
    if (!frame)
        return NULL;

    memcpy(frame, "PIXI", 4);
    frame[4] = 0; frame[5] = 0;                       /* word0 */
    frame[6] = (unsigned char)(type >> 8);            /* type BE16 */
    frame[7] = (unsigned char)(type & 0xFF);
    frame[8]  = (unsigned char)((total >> 24) & 0xFF);/* len BE32 */
    frame[9]  = (unsigned char)((total >> 16) & 0xFF);
    frame[10] = (unsigned char)((total >> 8) & 0xFF);
    frame[11] = (unsigned char)(total & 0xFF);
    frame[12] = frame[13] = frame[14] = frame[15] = 0;/* reserved */
    if (body_len)
        memcpy(frame + 16, body, body_len);

    unsigned short crc = crc16_frame(frame, 16 + body_len);
    frame[16 + body_len]     = (unsigned char)(crc >> 8);
    frame[16 + body_len + 1] = (unsigned char)(crc & 0xFF);
    *out_len = total;
    return frame;
}

/* 建立到 BU 的 mTLS 连接（复用 cam 证书，校验对端证书） */
static SSL *talkback_tls_connect(int port, int *fd_out) {
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", port);
    if (getaddrinfo(g_rtsp_host, portstr, &hints, &res) != 0)
        return NULL;

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return NULL;
    }

    struct timeval tv = { 8, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    fcntl(fd, F_SETFD, FD_CLOEXEC);

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        close(fd);
        return NULL;
    }
    freeaddrinfo(res);

    SSL *ssl = SSL_new(g_talkback_ctx);
    if (!ssl) {
        close(fd);
        return NULL;
    }
    SSL_set_fd(ssl, fd);
    SSL_set_tlsext_host_name(ssl, g_rtsp_host);
    if (SSL_connect(ssl) != 1) {
        SSL_free(ssl);
        close(fd);
        return NULL;
    }
    *fd_out = fd;
    return ssl;
}

static int tb_ssl_write_all(SSL *ssl, const unsigned char *data, size_t len) {
    while (len > 0) {
        int n = SSL_write(ssl, data, (int)len);
        if (n <= 0) {
            int e = SSL_get_error(ssl, n);
            fprintf(stderr, "[tb] SSL_write 失败 n=%d ssl_err=%d errno=%d(%s)\n",
                    n, e, errno, strerror(errno));
            return 0;
        }
        data += n;
        len -= (size_t)n;
    }
    return 1;
}

static int tb_ssl_read_exact(SSL *ssl, unsigned char *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        int n = SSL_read(ssl, buf + got, (int)(len - got));
        if (n <= 0)
            return 0;
        got += (size_t)n;
    }
    return 1;
}

/* 从 JSON 中提取整数字段值，失败返回 -1 */
static int json_get_int(const char *json, const char *key) {
    char pat[64];
    int n = snprintf(pat, sizeof pat, "\"%s\"", key);
    if (n <= 0)
        return -1;
    const char *p = strstr(json, pat);
    if (!p)
        return -1;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\t' || *p == ':' || *p == '"' ||
                  *p == '\r' || *p == '\n'))
        p++;
    return atoi(p);
}

/* 发送对讲配置帧到 BU 配置服务（端口 6000），并从响应中解析端口号 */
static int talkback_send_config(int enable, int volume, int *out_port) {
    char body[256];
    int n = snprintf(body, sizeof body,
                     "{\"enable\":%d,\"codec\":0,\"samplerate\":16000,"
                     "\"frame_len\":640,\"volume\":%d}", enable, volume);
    if (n < 0 || (size_t)n >= sizeof body)
        return 0;

    int fd = -1;
    SSL *ssl = talkback_tls_connect(TALKBACK_CFG_PORT, &fd);
    if (!ssl)
        return 0;

    size_t flen = 0;
    unsigned char *frame = build_pixi_frame(11, (const unsigned char *)body,
                                            (size_t)n, &flen);
    if (!frame) {
        SSL_free(ssl);
        close(fd);
        return 0;
    }

    int ok = tb_ssl_write_all(ssl, frame, flen);
    free(frame);
    if (!ok)
        goto out;

    /* 读取响应头 16 字节，尽力解析端口，失败不致命 */
    unsigned char hdr[16];
    if (tb_ssl_read_exact(ssl, hdr, sizeof hdr) && memcmp(hdr, "PIXI", 4) == 0) {
        unsigned int total = ((unsigned)hdr[8] << 24) | ((unsigned)hdr[9] << 16) |
                             ((unsigned)hdr[10] << 8) | (unsigned)hdr[11];
        if (total >= 18 && total <= 65536) {
            size_t rest_len = total - 16;
            unsigned char *rest = malloc(rest_len);
            if (rest) {
                if (tb_ssl_read_exact(ssl, rest, rest_len) && out_port) {
                    rest[rest_len - 2] = '\0';
                    int p = json_get_int((const char *)rest, "port");
                    if (p > 0)
                        *out_port = p;
                }
                free(rest);
            }
        }
    }
    ok = 1;

out:
    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(fd);
    return ok;
}

/* G.711 µ-law 编码（16-bit S16LE -> 8-bit），与 upload_talkback.py 一致 */
static unsigned char linear_to_ulaw(int sample) {
    unsigned char sign;
    int mag;
    if (sample < 0) {
        sign = 0x80;
        mag = -sample;
    } else {
        sign = 0x00;
        mag = sample;
    }
    const int clip = 32635;
    if (mag > clip)
        mag = clip;
    mag += 0x84; /* 132 */
    int seg;
    if (mag < 256)      seg = 0;
    else if (mag < 512)  seg = 1;
    else if (mag < 1024) seg = 2;
    else if (mag < 2048) seg = 3;
    else if (mag < 4096) seg = 4;
    else if (mag < 8192) seg = 5;
    else if (mag < 16384) seg = 6;
    else                 seg = 7;
    int mantissa = (mag >> (seg + 3)) & 0x0F;
    return (unsigned char)((~(sign | (seg << 4) | mantissa)) & 0xFF);
}

/* 关闭音频上行连接（需已持有 talkback_mutex） */
static void talkback_close_audio_locked(void) {
    if (g_tb_audio_ssl) {
        SSL_shutdown(g_tb_audio_ssl);
        SSL_free(g_tb_audio_ssl);
        g_tb_audio_ssl = NULL;
    }
    if (g_tb_audio_fd >= 0) {
        close(g_tb_audio_fd);
        g_tb_audio_fd = -1;
    }
    g_g711_len = 0;
}

/* 建立音频上行连接（mTLS 到 BU 12345） */
static int talkback_open_audio(int port) {
    int fd = -1;
    SSL *ssl = talkback_tls_connect(port, &fd);
    if (!ssl)
        return 0;

    pthread_mutex_lock(&talkback_mutex);
    talkback_close_audio_locked();
    g_tb_audio_ssl = ssl;
    g_tb_audio_fd = fd;
    g_tb_audio_port = port;
    g_tb_seq = 0;
    g_tb_ts = 0;
    g_talkback_enabled = 1;
    pthread_mutex_unlock(&talkback_mutex);
    return 1;
}

/* 音频上行连接失效后自动恢复：
   BU 端 talkback 服务点火后通常仍存活，先尝试直连 12345；
   若直连失败（服务已被销毁）则重新经 6000 端口点火再连。 */
static int talkback_reconnect(void) {
    time_t now = time(NULL);
    if (now - g_tb_last_reconnect < 2)
        return 0;   /* 2 秒内不重复重连，避免重连风暴 */
    g_tb_last_reconnect = now;

    pthread_mutex_lock(&g_tb_cfg_mutex);

    int port = g_tb_audio_port > 0 ? g_tb_audio_port : TALKBACK_AUDIO_PORT;
    int fd = -1;
    SSL *ssl = talkback_tls_connect(port, &fd);
    if (!ssl) {
        port = TALKBACK_AUDIO_PORT;
        if (!talkback_send_config(1, g_volume, &port)) {
            pthread_mutex_unlock(&g_tb_cfg_mutex);
            return 0;
        }
        ssl = talkback_tls_connect(port, &fd);
        if (!ssl) {
            pthread_mutex_unlock(&g_tb_cfg_mutex);
            return 0;
        }
    }

    pthread_mutex_lock(&talkback_mutex);
    talkback_close_audio_locked();
    g_tb_audio_ssl = ssl;
    g_tb_audio_fd = fd;
    g_tb_audio_port = port;
    g_tb_seq = 0;
    g_tb_ts = 0;
    g_talkback_enabled = 1;
    pthread_mutex_unlock(&talkback_mutex);

    pthread_mutex_unlock(&g_tb_cfg_mutex);
    fprintf(stderr, "[tb] 自动重连成功 (port=%d)\n", port);
    return 1;
}

/* 开启/关闭对讲 */
static int talkback_set_enabled(int enable) {
    pthread_mutex_lock(&g_tb_cfg_mutex);

    pthread_mutex_lock(&talkback_mutex);
    int cur = g_talkback_enabled;
    pthread_mutex_unlock(&talkback_mutex);

    if (enable == cur) {
        pthread_mutex_unlock(&g_tb_cfg_mutex);
        return 1;
    }

    int port = TALKBACK_AUDIO_PORT;
    int rc = talkback_send_config(enable, g_volume, &port);
    if (rc && enable) {
        rc = talkback_open_audio(port);
    } else if (rc && !enable) {
        pthread_mutex_lock(&talkback_mutex);
        talkback_close_audio_locked();
        g_talkback_enabled = 0;
        pthread_mutex_unlock(&talkback_mutex);
    }

    pthread_mutex_unlock(&g_tb_cfg_mutex);
    return rc;
}

/* 设置音量增益，范围 [-30, 60] */
static int talkback_set_volume(int vol) {
    if (vol < -30) vol = -30;
    if (vol > 60)  vol = 60;

    pthread_mutex_lock(&g_tb_cfg_mutex);
    g_volume = vol;

    pthread_mutex_lock(&talkback_mutex);
    int enabled = g_talkback_enabled;
    pthread_mutex_unlock(&talkback_mutex);

    int rc = 1;
    if (enabled) {
        int port = TALKBACK_AUDIO_PORT;
        rc = talkback_send_config(1, g_volume, &port);
        if (rc)
            rc = talkback_open_audio(port);
    }

    pthread_mutex_unlock(&g_tb_cfg_mutex);
    return rc;
}

/* 接收 Web 端 PCM(S16LE 16kHz mono) 数据，编码 G.711 并作为 RTP 交错帧上行 */
static int talkback_send_pcm(const unsigned char *pcm, size_t len) {
    if (len == 0)
        return 1;

    pthread_mutex_lock(&talkback_mutex);
    int enabled = g_talkback_enabled;
    if (!g_tb_audio_ssl) {
        pthread_mutex_unlock(&talkback_mutex);
        /* 连接失效（可能因发送停顿被 BU 端关闭会话），用户仍在对讲则自动重连 */
        if (enabled && talkback_reconnect()) {
            pthread_mutex_lock(&talkback_mutex);
            if (!g_tb_audio_ssl) {
                pthread_mutex_unlock(&talkback_mutex);
                return 0;
            }
        } else {
            fprintf(stderr, "[tb] send_pcm: 无音频连接 (g_tb_audio_ssl=NULL), len=%zu\n", len);
            return 0;
        }
    }

    size_t room = sizeof g_g711_buf - g_g711_len;
    size_t keep = len < room ? len : room;
    memcpy(g_g711_buf + g_g711_len, pcm, keep);
    g_g711_len += keep;

    int ok = 1;
    while (g_g711_len >= 1280) {
        unsigned char payload[640];
        const short *s = (const short *)g_g711_buf;
        for (int i = 0; i < 640; i++)
            payload[i] = linear_to_ulaw((int)s[i]);

        unsigned char rtp[12 + 640];
        rtp[0] = 0x80;
        rtp[1] = G711_PT_PCMU;
        rtp[2] = (unsigned char)(g_tb_seq >> 8);
        rtp[3] = (unsigned char)(g_tb_seq & 0xFF);
        rtp[4] = (unsigned char)((g_tb_ts >> 24) & 0xFF);
        rtp[5] = (unsigned char)((g_tb_ts >> 16) & 0xFF);
        rtp[6] = (unsigned char)((g_tb_ts >> 8) & 0xFF);
        rtp[7] = (unsigned char)(g_tb_ts & 0xFF);
        unsigned int ssrc = TALKBACK_SSRC;
        rtp[8]  = (unsigned char)((ssrc >> 24) & 0xFF);
        rtp[9]  = (unsigned char)((ssrc >> 16) & 0xFF);
        rtp[10] = (unsigned char)((ssrc >> 8) & 0xFF);
        rtp[11] = (unsigned char)(ssrc & 0xFF);
        memcpy(rtp + 12, payload, 640);

        unsigned char frame[4 + 12 + 640];
        unsigned short rtp_len = (unsigned short)(12 + 640);
        frame[0] = '$';
        frame[1] = 0;
        frame[2] = (unsigned char)(rtp_len >> 8);
        frame[3] = (unsigned char)(rtp_len & 0xFF);
        memcpy(frame + 4, rtp, rtp_len);

        if (!tb_ssl_write_all(g_tb_audio_ssl, frame, 4 + rtp_len)) {
            ok = 0;
            break;
        }
        g_tb_seq = (unsigned short)(g_tb_seq + 1);
        g_tb_ts += 640;
        memmove(g_g711_buf, g_g711_buf + 1280, g_g711_len - 1280);
        g_g711_len -= 1280;
    }

    if (!ok) {
        talkback_close_audio_locked();
        /* 保留 g_talkback_enabled（用户对讲意图），下次 send_pcm 会自动重连 */
    }
    pthread_mutex_unlock(&talkback_mutex);
    return ok;
}

static void *client_handler(void *arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv = { 30, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    char req[16384];
    int close_conn = 1;

    do {
        int n = http_read_request(fd, req, sizeof req);
        if (n <= 0)
            break;

        char *line_end = strstr(req, "\r\n");
        if (!line_end)
            break;

        char method[16] = { 0 }, path[1024] = { 0 }, ver[16] = { 0 };
        sscanf(req, "%15s %1023s %15s", method, path, ver);

        /* 去掉 HTTP BASE_URL 前缀，便于 nginx 代理时前缀透传 */
        const char *route = strip_http_base(path);

        close_conn = 1;
        if (strncmp(ver, "HTTP/1.1", 8) == 0 &&
            header_has_value(req, "Connection:", "keep-alive")) {
            close_conn = 0;
        }

        if (strcmp(method, "GET") == 0) {
            handle_get(fd, route, &close_conn);
        } else if (strcmp(method, "HEAD") == 0) {
            handle_head(fd, route);
        } else if (strcmp(method, "POST") == 0) {
            /* 读取请求体（依据 Content-Length） */
            long clen = http_content_length(req);
            char *body = NULL;
            size_t body_len = 0;
            if (clen < 0)
                clen = 0;
            if (clen > 0 && clen < 1 << 20) {
                /* req 中可能已经读入了部分 body */
                char *hend = memmem(req, (size_t)n, "\r\n\r\n", 4);
                size_t hlen = hend ? (size_t)(hend - req) + 4 : (size_t)n;
                size_t already = (size_t)n > hlen ? (size_t)n - hlen : 0;

                body = malloc((size_t)clen + 1);
                if (!body) {
                    send_line(fd, "HTTP/1.1 500 Internal Server Error\r\n");
                    send_line(fd, "Content-Length: 0\r\n");
                    send_line(fd, "\r\n");
                    close_conn = 1;
                    continue;
                }
                size_t copied = already < (size_t)clen ? already : (size_t)clen;
                if (copied)
                    memcpy(body, req + hlen, copied);
                size_t got = copied;
                while (got < (size_t)clen) {
                    ssize_t r = read(fd, body + got, (size_t)clen - got);
                    if (r <= 0)
                        break;
                    got += (size_t)r;
                }
                if (got < (size_t)clen) {
                    free(body);
                    send_line(fd, "HTTP/1.1 400 Bad Request\r\n");
                    send_line(fd, "Content-Length: 0\r\n");
                    send_line(fd, "\r\n");
                    close_conn = 1;
                    continue;
                }
                body[clen] = '\0';
                body_len = (size_t)clen;
            }
            handle_post(fd, route, body ? body : "", body_len);
            free(body);
            close_conn = 1; /* POST 响应后关闭连接，简化 body 流处理 */
        } else {
            send_line(fd, "HTTP/1.1 501 Unsupported method\r\n");
            send_line(fd, "Content-Length: 0\r\n");
            send_line(fd, "\r\n");
            close_conn = 1;
        }
    } while (!close_conn && running);

    client_deregister(fd);
    close(fd);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
static void on_signal(int sig) {
    (void)sig;
    running = 0;
    if (g_listen_fd >= 0)
        close(g_listen_fd);
}

static void usage(const char *prog) {
    printf(
        "用法: %s [选项] [http端口]\n"
        "\n"
        "Baby Monitor rtsps 直连拉流 -> fMP4(H264+AAC) 流式输出服务\n"
        "\n"
        "选项:\n"
        "  -H, --host HOST        RTSP 服务器地址        (默认: %s)\n"
        "  -P, --rtsp-port PORT   RTSP 端口              (默认: %d)\n"
        "  -u, --base-url URL     RTSP 基础 URL          (默认: %s)\n"
        "  -f, --ffmpeg PATH      ffmpeg 可执行文件路径   (默认: %s)\n"
        "  -p, --http-port PORT   HTTP 监听端口          (默认: %d)\n"
        "  -B, --http-base PATH   HTTP 路径前缀(用于nginx)(默认: 无)\n"
        "  -m, --max-clients N    同时允许的客户端数      (默认: %d)\n"
        "  -C, --cert-dir DIR     证书目录              (默认: %s)\n"
        "  -h, --help             显示本帮助\n"
        "\n"
        "示例:\n"
        "  %s\n"
        "  %s --host 192.168.1.100 --rtsp-port 554 \\\n"
        "      --base-url rtsp://192.168.1.100:554/ch0\n"
        "  %s -p 9000\n"
        "  %s -m 5\n"
        "  %s --http-base /baby_monitor\n",
        prog,
        g_rtsp_host, g_rtsp_port, g_base_url, g_ffmpeg, DEFAULT_HTTP_PORT,
        g_max_clients, g_cert_dir,
        prog, prog, prog, prog, prog);
}

int main(int argc, char **argv) {
    static const struct option long_opts[] = {
        { "host",        required_argument, NULL, 'H' },
        { "rtsp-port",   required_argument, NULL, 'P' },
        { "base-url",    required_argument, NULL, 'u' },
        { "ffmpeg",      required_argument, NULL, 'f' },
        { "http-port",   required_argument, NULL, 'p' },
        { "http-base",   required_argument, NULL, 'B' },
        { "max-clients", required_argument, NULL, 'm' },
        { "cert-dir",    required_argument, NULL, 'C' },
        { "help",        no_argument,       NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };

    int http_port = DEFAULT_HTTP_PORT;
    int c;
    while ((c = getopt_long(argc, argv, "H:P:u:f:p:B:m:C:h", long_opts, NULL)) != -1) {
        switch (c) {
        case 'H':
            snprintf(g_rtsp_host, sizeof g_rtsp_host, "%s", optarg);
            break;
        case 'P':
            g_rtsp_port = atoi(optarg);
            break;
        case 'u':
            snprintf(g_base_url, sizeof g_base_url, "%s", optarg);
            break;
        case 'f':
            snprintf(g_ffmpeg, sizeof g_ffmpeg, "%s", optarg);
            break;
        case 'p':
            http_port = atoi(optarg);
            break;
        case 'B':
            snprintf(g_http_base, sizeof g_http_base, "%s", optarg);
            break;
        case 'm':
            g_max_clients = atoi(optarg);
            if (g_max_clients < 1)
                g_max_clients = 1;
            break;
        case 'C':
            snprintf(g_cert_dir, sizeof g_cert_dir, "%s", optarg);
            break;
        case 'h':
            usage(argv[0]);
            return 0;
        default:
            usage(argv[0]);
            return 2;
        }
    }
    /* 依据证书目录生成三个证书文件的完整路径 (%.100s 限制目录长度, 避免溢出告警) */
    snprintf(g_ca_file,   sizeof g_ca_file,   "%.100s/ca_cert.pem",  g_cert_dir);
    snprintf(g_cert_file, sizeof g_cert_file, "%.100s/cam_cert.pem", g_cert_dir);
    snprintf(g_key_file,  sizeof g_key_file,  "%.100s/cam_key.pem",  g_cert_dir);

    /* 兼容旧用法：位置参数作为 HTTP 监听端口 */
    if (optind < argc)
        http_port = atoi(argv[optind]);

    http_base_normalize();

    /* 按最大客户端数分配连接登记表 */
    g_client_fds = calloc((size_t)g_max_clients, sizeof(int));
    if (!g_client_fds) {
        fprintf(stderr, "[!] 内存分配失败\n");
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    /* 对讲/配置服务的 mTLS 上下文：校验对端证书（CA）并携带 cam 证书 */
    g_talkback_ctx = SSL_CTX_new(TLS_client_method());
    if (g_talkback_ctx) {
        SSL_CTX_set_verify(g_talkback_ctx, SSL_VERIFY_PEER, NULL);

        BIO *cabio = BIO_new_mem_buf(
            _binary_config_plain_cert_ca_cert_pem_start,
            (int)(_binary_config_plain_cert_ca_cert_pem_end -
                  _binary_config_plain_cert_ca_cert_pem_start));
        X509_STORE *store = SSL_CTX_get_cert_store(g_talkback_ctx);
        X509 *ca;
        while ((ca = PEM_read_bio_X509(cabio, NULL, NULL, NULL)) != NULL) {
            X509_STORE_add_cert(store, ca);
            X509_free(ca);
        }
        BIO_free(cabio);

        use_cert_chain_mem(g_talkback_ctx,
                           _binary_config_plain_cert_cam_cert_pem_start,
                           (size_t)(_binary_config_plain_cert_cam_cert_pem_end -
                                    _binary_config_plain_cert_cam_cert_pem_start));
        use_privkey_mem(g_talkback_ctx,
                        _binary_config_plain_cert_cam_key_pem_start,
                        (size_t)(_binary_config_plain_cert_cam_key_pem_end -
                                 _binary_config_plain_cert_cam_key_pem_start));
        SSL_CTX_check_private_key(g_talkback_ctx);
    } else {
        fprintf(stderr, "[!] talkback SSL_CTX_new 失败\n");
    }

    pthread_t worker;
    if (pthread_create(&worker, NULL, stream_worker, NULL) == 0)
        pthread_detach(worker);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        fprintf(stderr, "[!] socket 失败\n");
        return 1;
    }
    int yes = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons((uint16_t)http_port);

    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        fprintf(stderr, "[!] bind 失败\n");
        close(lfd);
        return 1;
    }
    if (listen(lfd, 128) != 0) {
        fprintf(stderr, "[!] listen 失败\n");
        close(lfd);
        return 1;
    }
    g_listen_fd = lfd;

    printf("[*] HTTP 服务已启动: http://0.0.0.0:%d  (Ctrl-C 停止)\n", http_port);
    printf("[*] 最大并发客户端数: %d\n", g_max_clients);

    while (running) {
        struct sockaddr_in cli;
        socklen_t clen = sizeof cli;
        int cfd = accept(lfd, (struct sockaddr *)&cli, &clen);
        if (cfd < 0) {
            if (!running)
                break;
            continue;
        }
        client_register(cfd);
        pthread_t th;
        if (pthread_create(&th, NULL, client_handler, (void *)(intptr_t)cfd) != 0) {
            client_deregister(cfd);
            close(cfd);
        } else {
            pthread_detach(th);
        }
    }

    running = 0;
    if (lfd >= 0)
        close(lfd);
    sleep(1);

    /* 关闭对讲音频连接 */
    pthread_mutex_lock(&talkback_mutex);
    talkback_close_audio_locked();
    g_talkback_enabled = 0;
    pthread_mutex_unlock(&talkback_mutex);

    if (g_talkback_ctx)
        SSL_CTX_free(g_talkback_ctx);
    printf("[*] 已停止\n");
    return 0;
}