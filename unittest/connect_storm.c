// 建连风暴：每个线程循环 connect -> CONNECT(v5, 显式 client id) -> CONNACK -> DISCONNECT -> close。
// client id 前缀 pr9-storm-。用法：./connect_storm <port> <threads> <connections_per_thread>
// 输出：总速率（conn/s）与 CONNECT->CONNACK 延迟 p50/p90/p99（ms）。
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int g_port;
static int g_per_thread;

typedef struct
{
  int id;
  int ok;
  int failed;
  double* lat_ms;
} Worker;

static double now_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int read_full(int fd, unsigned char* buf, int len)
{
  int got = 0;
  while (got < len) {
    int n = (int)recv(fd, buf + got, len - got, 0);
    if (n <= 0) return -1;
    got += n;
  }
  return 0;
}

static int one_connect(int tid, int seq, double* lat)
{
  int ret = -1;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)g_port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  char cid[64];
  int cid_len = snprintf(cid, sizeof(cid), "pr9-storm-%d-%d", tid, seq);
  unsigned char pkt[128];
  int body = 10 + 1 + 2 + cid_len;  // 可变报头 10 + 属性长度 1 + client id
  int off = 0;
  pkt[off++] = 0x10;
  pkt[off++] = (unsigned char)body;
  const unsigned char vh[] = {0x00, 0x04, 'M', 'Q', 'T', 'T', 0x05, 0x02, 0x00, 0x3c, 0x00};
  memcpy(pkt + off, vh, sizeof(vh));
  off += sizeof(vh);
  pkt[off++] = (unsigned char)(cid_len >> 8);
  pkt[off++] = (unsigned char)(cid_len & 0xff);
  memcpy(pkt + off, cid, cid_len);
  off += cid_len;
  double t0 = now_ms();
  if (fd >= 0 && connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0 &&
      send(fd, pkt, off, 0) == off) {
    unsigned char hdr[2];
    unsigned char rest[256];
    if (read_full(fd, hdr, 2) == 0 && hdr[0] == 0x20 && read_full(fd, rest, hdr[1]) == 0 &&
        rest[1] == 0x00) {
      *lat = now_ms() - t0;
      const unsigned char disc[] = {0xe0, 0x00};
      (void)send(fd, disc, 2, 0);
      ret = 0;
    }
  }
  if (fd >= 0) close(fd);
  return ret;
}

static void* run(void* arg)
{
  Worker* w = (Worker*)arg;
  for (int i = 0; i < g_per_thread; ++i) {
    double lat = 0;
    if (one_connect(w->id, i, &lat) == 0) {
      w->lat_ms[w->ok++] = lat;
    } else {
      w->failed++;
    }
  }
  return NULL;
}

static int cmp(const void* a, const void* b)
{
  double x = *(const double*)a, y = *(const double*)b;
  return x < y ? -1 : (x > y ? 1 : 0);
}

int main(int argc, char** argv)
{
  if (argc < 4) {
    fprintf(stderr, "usage: %s <port> <threads> <connections_per_thread>\n", argv[0]);
    return 2;
  }
  g_port = atoi(argv[1]);
  int threads = atoi(argv[2]);
  g_per_thread = atoi(argv[3]);
  Worker* ws = calloc(threads, sizeof(Worker));
  pthread_t* ts = calloc(threads, sizeof(pthread_t));
  double t0 = now_ms();
  for (int i = 0; i < threads; ++i) {
    ws[i].id = i;
    ws[i].lat_ms = calloc(g_per_thread, sizeof(double));
    pthread_create(&ts[i], NULL, run, &ws[i]);
  }
  int ok = 0, failed = 0;
  for (int i = 0; i < threads; ++i) {
    pthread_join(ts[i], NULL);
    ok += ws[i].ok;
    failed += ws[i].failed;
  }
  double elapsed = now_ms() - t0;
  double* all = calloc(ok > 0 ? ok : 1, sizeof(double));
  int k = 0;
  for (int i = 0; i < threads; ++i)
    for (int j = 0; j < ws[i].ok; ++j) all[k++] = ws[i].lat_ms[j];
  qsort(all, ok, sizeof(double), cmp);
  printf("ok=%d failed=%d elapsed=%.1fms rate=%.0f/s p50=%.3fms p90=%.3fms p99=%.3fms\n", ok,
         failed, elapsed, ok * 1000.0 / elapsed, ok ? all[ok / 2] : 0, ok ? all[(int)(ok * 0.9)] : 0,
         ok ? all[(int)(ok * 0.99)] : 0);
  return failed == 0 ? 0 : 1;
}
