/* Fast unlimited-rate MQTT 3.1.1 QoS1 publisher used by
 * multi_pub_qos1_integration.py. No broker/runtime dependency. */
#include <arpa/inet.h>
#include <errno.h>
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

struct pub {
  int fd;
  int window;
  volatile int inflight;
  volatile int stop;
  volatile unsigned long acked;
  volatile unsigned long acked_ok;
  volatile unsigned long acked_quota;
  pthread_t ack_th;
};

static int write_all(int fd, const void *buf, size_t n) {
  const unsigned char *p = buf;
  while (n) {
    ssize_t k = write(fd, p, n);
    if (k < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (k == 0)
      return -1;
    p += (size_t)k;
    n -= (size_t)k;
  }
  return 0;
}

static int read_exact(int fd, unsigned char* buf, size_t n);
static int read_packet(int fd, unsigned char* type, unsigned char* body, size_t cap,
                       size_t* rem_out);

static int encode_remaining(unsigned char *out, size_t size) {
  int n = 0;
  do {
    unsigned char byte = (unsigned char)(size % 128);
    size /= 128;
    if (size)
      byte |= 0x80;
    out[n++] = byte;
  } while (size && n < 4);
  return n;
}

static int mqtt_connect(int fd, const char* client_id, int protocol)
{
  unsigned char body[160];
  size_t off = 0;
  size_t id_len = strlen(client_id);
  /* protocol name MQTT, level 4 or 5, flags=clean, keepalive 60 */
  body[off++] = 0;
  body[off++] = 4;
  memcpy(body + off, "MQTT", 4);
  off += 4;
  body[off++] = (unsigned char)protocol;
  body[off++] = 0x02;
  body[off++] = 0;
  body[off++] = 60;
  if (protocol >= 5)
    body[off++] = 0; /* empty CONNECT properties */
  body[off++] = (unsigned char)(id_len >> 8);
  body[off++] = (unsigned char)(id_len);
  memcpy(body + off, client_id, id_len);
  off += id_len;
  unsigned char pkt[192];
  size_t i = 0;
  pkt[i++] = 0x10;
  i += (size_t)encode_remaining(pkt + i, off);
  memcpy(pkt + i, body, off);
  i += off;
  if (write_all(fd, pkt, i) != 0)
    return -1;
  unsigned char type = 0;
  unsigned char ack[32];
  size_t rem = 0;
  if (read_packet(fd, &type, ack, sizeof(ack), &rem) != 0)
    return -1;
  if (type != 0x20 || rem < 2 || ack[1] != 0)
    return -1;
  return 0;
}

static int read_packet(int fd, unsigned char* type, unsigned char* body, size_t cap,
                       size_t* rem_out)
{
  unsigned char first = 0;
  if (read_exact(fd, &first, 1) != 0)
    return -1;
  size_t rem = 0;
  unsigned shift = 0;
  int more = 1;
  int n = 0;
  while (more && n < 4) {
    unsigned char byte = 0;
    if (read_exact(fd, &byte, 1) != 0)
      return -1;
    rem += (size_t)(byte & 0x7f) << shift;
    shift += 7;
    more = (byte & 0x80) != 0;
    n++;
  }
  if (more || rem > cap)
    return -1;
  if (rem > 0 && read_exact(fd, body, rem) != 0)
    return -1;
  *type = first;
  *rem_out = rem;
  return 0;
}

static int read_exact(int fd, unsigned char *buf, size_t n) {
  size_t got = 0;
  while (got < n) {
    ssize_t k = read(fd, buf + got, n - got);
    if (k <= 0)
      return -1;
    got += (size_t)k;
  }
  return 0;
}

static void *ack_reader(void *arg) {
  struct pub *p = arg;
  while (!p->stop) {
    unsigned char hdr[2];
    if (read_exact(p->fd, hdr, 2) != 0)
      break;
    size_t rem = (size_t)(hdr[1] & 0x7f);
    /* remaining length is one byte for PUBACK/PUBREC/PUBCOMP (2-byte payload) */
    unsigned shift = 7;
    size_t idx = 0;
    unsigned char extra;
    while (hdr[1] & 0x80) {
      if (read_exact(p->fd, &extra, 1) != 0)
        goto done;
      rem += (size_t)(extra & 0x7f) << shift;
      shift += 7;
      if (++idx > 3)
        goto done;
      if (!(extra & 0x80))
        break;
    }
    if (rem > 16) {
      /* unexpected; drain and exit */
      unsigned char junk[256];
      while (rem) {
        size_t chunk = rem > sizeof(junk) ? sizeof(junk) : rem;
        if (read_exact(p->fd, junk, chunk) != 0)
          goto done;
        rem -= chunk;
      }
      continue;
    }
    unsigned char body[16];
    if (rem && read_exact(p->fd, body, rem) != 0)
      break;
    unsigned type = hdr[0] >> 4;
    if (type == 4 || type == 7) { /* PUBACK / PUBCOMP */
      int reason = (rem >= 3) ? (int)body[2] : 0;
      p->acked++;
      if (reason == 0x97)
        p->acked_quota++;
      else if (reason == 0)
        p->acked_ok++;
      p->inflight--;
    } else if (type == 5 && rem >= 2) { /* PUBREC -> PUBREL */
      unsigned char rel[4] = {0x62, 2, body[0], body[1]};
      if (write_all(p->fd, rel, 4) != 0)
        break;
    }
  }
done:
  return NULL;
}

struct flood_arg {
  const char *host;
  int port;
  const char *topic;
  int index;
  int seconds;
  int window;
  int payload;
  int protocol;
  const char* prefix;
  unsigned long sent;
  unsigned long acked;
  unsigned long acked_ok;
  unsigned long acked_quota;
  int rc;
};

static void *flood_one(void *arg) {
  struct flood_arg *a = arg;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    a->rc = 1;
    return NULL;
  }
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  int bufsz = 1 << 20;
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)a->port);
  if (inet_pton(AF_INET, a->host, &addr.sin_addr) != 1) {
    close(fd);
    a->rc = 2;
    return NULL;
  }
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    a->rc = 3;
    return NULL;
  }
  char client_id[64];
  snprintf(client_id, sizeof(client_id), "%s%d", a->prefix ? a->prefix : "starve-pub-", a->index);
  if (mqtt_connect(fd, client_id, a->protocol ? a->protocol : 4) != 0) {
    close(fd);
    a->rc = 4;
    return NULL;
  }
  struct pub p;
  memset(&p, 0, sizeof(p));
  p.fd = fd;
  p.window = a->window;
  pthread_create(&p.ack_th, NULL, ack_reader, &p);

  size_t tlen = strlen(a->topic);
  const int protocol = a->protocol ? a->protocol : 4;
  /* MQTT 5 QoS>0 PUBLISH inserts one properties-length byte after the packet id. */
  const size_t props = protocol >= 5 ? 1 : 0;
  size_t body_len = 2 + tlen + 2 + props + (size_t)a->payload;
  unsigned char remenc[4];
  int remn = encode_remaining(remenc, body_len);
  size_t pkt_len = 1 + (size_t)remn + body_len;
  unsigned char *pkt = malloc(pkt_len);
  if (!pkt) {
    p.stop = 1;
    shutdown(fd, SHUT_RDWR);
    pthread_join(p.ack_th, NULL);
    close(fd);
    a->rc = 5;
    return NULL;
  }
  size_t o = 0;
  pkt[o++] = 0x32;
  memcpy(pkt + o, remenc, (size_t)remn);
  o += (size_t)remn;
  pkt[o++] = (unsigned char)(tlen >> 8);
  pkt[o++] = (unsigned char)tlen;
  memcpy(pkt + o, a->topic, tlen);
  o += tlen;
  size_t pid_off = o;
  o += 2;
  if (props)
    pkt[o++] = 0;
  unsigned char* payload = pkt + o;
  memset(payload, 'x', (size_t)a->payload);
  /* 12 字节及以上：前 4 字节是发布者序号，接着 8 字节是本连接的发送序号。 */
  if (a->payload >= 12) {
    uint32_t who = (uint32_t)a->index;
    payload[0] = (unsigned char)(who >> 24);
    payload[1] = (unsigned char)(who >> 16);
    payload[2] = (unsigned char)(who >> 8);
    payload[3] = (unsigned char)who;
  }

  struct timespec start, now;
  clock_gettime(CLOCK_MONOTONIC, &start);
  uint16_t pid = 1;
  unsigned long sent = 0;
  unsigned long seq = 0;
  for (;;) {
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec - start.tv_sec >= a->seconds)
      break;
    while (p.inflight >= p.window) {
      clock_gettime(CLOCK_MONOTONIC, &now);
      if (now.tv_sec - start.tv_sec >= a->seconds)
        goto stop;
      usleep(50);
    }
    pkt[pid_off] = (unsigned char)(pid >> 8);
    pkt[pid_off + 1] = (unsigned char)pid;
    if (a->payload >= 12) {
      unsigned long n = seq++;
      payload[4] = (unsigned char)(n >> 56);
      payload[5] = (unsigned char)(n >> 48);
      payload[6] = (unsigned char)(n >> 40);
      payload[7] = (unsigned char)(n >> 32);
      payload[8] = (unsigned char)(n >> 24);
      payload[9] = (unsigned char)(n >> 16);
      payload[10] = (unsigned char)(n >> 8);
      payload[11] = (unsigned char)n;
    }
    if (pid == 65535)
      pid = 1;
    else
      pid++;
    p.inflight++;
    if (write_all(fd, pkt, pkt_len) != 0)
      break;
    sent++;
  }
stop:
  /* brief drain so final PUBACKs can arrive */
  usleep(200 * 1000);
  p.stop = 1;
  shutdown(fd, SHUT_RD);
  pthread_join(p.ack_th, NULL);
  close(fd);
  free(pkt);
  a->sent = sent;
  a->acked = p.acked;
  a->acked_ok = p.acked_ok;
  a->acked_quota = p.acked_quota;
  a->rc = 0;
  return NULL;
}

static int mqtt_subscribe(int fd, const char* topic)
{
  size_t tlen = strlen(topic);
  unsigned char body[256];
  size_t off = 0;
  if (tlen > 200)
    return -1;
  body[off++] = 0;
  body[off++] = 1;
  body[off++] = 0; /* MQTT 5 empty properties */
  body[off++] = (unsigned char)(tlen >> 8);
  body[off++] = (unsigned char)tlen;
  memcpy(body + off, topic, tlen);
  off += tlen;
  body[off++] = 0;
  unsigned char pkt[320];
  size_t i = 0;
  pkt[i++] = 0x82;
  i += (size_t)encode_remaining(pkt + i, off);
  memcpy(pkt + i, body, off);
  i += off;
  if (write_all(fd, pkt, i) != 0)
    return -1;
  unsigned char type = 0;
  unsigned char ack[64];
  size_t rem = 0;
  if (read_packet(fd, &type, ack, sizeof(ack), &rem) != 0)
    return -1;
  if ((type >> 4) != 9 || rem < 3 || ack[rem - 1] >= 0x80)
    return -1;
  return 0;
}

static int cmp_u64(const void* left, const void* right)
{
  uint64_t a = *(const uint64_t*)left;
  uint64_t b = *(const uint64_t*)right;
  if (a < b)
    return -1;
  if (a > b)
    return 1;
  return 0;
}

static int publish_latency_ns(unsigned char type, const unsigned char* body, size_t rem,
                              uint64_t* out)
{
  int qos = (type >> 1) & 3;
  if ((type >> 4) != 3 || rem < 2)
    return -1;
  size_t tlen = ((size_t)body[0] << 8) | body[1];
  size_t index = 2 + tlen;
  if (qos)
    index += 2;
  if (index >= rem)
    return -1;
  size_t props = body[index];
  index += 1 + props;
  if (index + 8 > rem)
    return -1;
  uint64_t sent = 0;
  int i;
  for (i = 0; i < 8; i++)
    sent = (sent << 8) | body[index + i];
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  uint64_t now_ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
  *out = now_ns > sent ? now_ns - sent : 0;
  return 0;
}

struct bufread
{
  int fd;
  unsigned char data[1 << 16];
  size_t len;
  size_t off;
};

static int buf_exact(struct bufread* in, unsigned char* dst, size_t n)
{
  while (n > 0) {
    if (in->off >= in->len) {
      ssize_t got = read(in->fd, in->data, sizeof(in->data));
      if (got <= 0)
        return -1;
      in->len = (size_t)got;
      in->off = 0;
    }
    size_t have = in->len - in->off;
    size_t take = have < n ? have : n;
    memcpy(dst, in->data + in->off, take);
    in->off += take;
    dst += take;
    n -= take;
  }
  return 0;
}

static int buf_packet(struct bufread* in, unsigned char* type, unsigned char* body, size_t cap,
                      size_t* rem_out)
{
  unsigned char first = 0;
  if (buf_exact(in, &first, 1) != 0)
    return -1;
  size_t rem = 0;
  unsigned shift = 0;
  int more = 1;
  int n = 0;
  while (more && n < 4) {
    unsigned char byte = 0;
    if (buf_exact(in, &byte, 1) != 0)
      return -1;
    rem += (size_t)(byte & 0x7f) << shift;
    shift += 7;
    more = (byte & 0x80) != 0;
    n++;
  }
  if (more || rem > cap)
    return -1;
  if (rem > 0 && buf_exact(in, body, rem) != 0)
    return -1;
  *type = first;
  *rem_out = rem;
  return 0;
}

static unsigned long read_publishes(int fd, unsigned long expected)
{
  struct bufread in;
  memset(&in, 0, sizeof(in));
  in.fd = fd;
  unsigned long got = 0;
  while (got < expected) {
    unsigned char type = 0;
    unsigned char body[512];
    size_t rem = 0;
    if (buf_packet(&in, &type, body, sizeof(body), &rem) != 0)
      break;
    if ((type >> 4) == 3)
      got++;
  }
  return got;
}

struct drain_job
{
  int fd;
  unsigned long expected;
  unsigned long got;
};

static void* drain_thread(void* arg)
{
  struct drain_job* job = arg;
  job->got = read_publishes(job->fd, job->expected);
  return NULL;
}

/* 先停读 250ms 触发一次 EAGAIN，排空 warmup 条，静置 1.8s，再全速读 burst 条。 */
static int run_stall_recover(int argc, char** argv)
{
  if (argc != 8) {
    fprintf(stderr, "usage: %s stall-recover host port topic client_id warmup burst\n", argv[0]);
    return 2;
  }
  const char* host = argv[2];
  int port = atoi(argv[3]);
  const char* topic = argv[4];
  const char* client_id = argv[5];
  unsigned long warmup = strtoul(argv[6], NULL, 10);
  unsigned long burst = strtoul(argv[7], NULL, 10);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return 1;
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  int bufsz = 4 << 20;
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  if (inet_pton(AF_INET, host, &addr.sin_addr) != 1 ||
      connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0 ||
      mqtt_connect(fd, client_id, 5) != 0 || mqtt_subscribe(fd, topic) != 0) {
    close(fd);
    return 4;
  }
  printf("recv ready\n");
  fflush(stdout);
  usleep(250000);
  unsigned long drained = read_publishes(fd, warmup);
  printf("drained %lu\n", drained);
  fflush(stdout);
  if (drained != warmup) {
    close(fd);
    return 1;
  }
  usleep(1800000);
  /* 先堵住在 read 上，再放开发布端，避免慢启动窗口里没人读。 */
  struct drain_job job;
  job.fd = fd;
  job.expected = burst;
  job.got = 0;
  pthread_t reader;
  if (pthread_create(&reader, NULL, drain_thread, &job) != 0) {
    close(fd);
    return 1;
  }
  usleep(20000);
  printf("burst ready\n");
  fflush(stdout);
  pthread_join(reader, NULL);
  printf("recv count=%lu\n", job.got);
  fflush(stdout);
  close(fd);
  return job.got == burst ? 0 : 1;
}

static int run_recv(int argc, char** argv)
{
  int latency = argc == 8 && strcmp(argv[7], "lat") == 0;
  if (argc != 7 && !latency) {
    fprintf(stderr, "usage: %s recv host port topic client_id expected [lat]\n", argv[0]);
    return 2;
  }
  const char* host = argv[2];
  int port = atoi(argv[3]);
  const char* topic = argv[4];
  const char* client_id = argv[5];
  unsigned long expected = strtoul(argv[6], NULL, 10);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return 1;
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  int bufsz = 1 << 20;
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  if (inet_pton(AF_INET, host, &addr.sin_addr) != 1 ||
      connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0 ||
      mqtt_connect(fd, client_id, 5) != 0 || mqtt_subscribe(fd, topic) != 0) {
    close(fd);
    return 4;
  }
  printf("recv ready\n");
  fflush(stdout);
  unsigned long got = 0;
  uint64_t* samples = NULL;
  struct bufread in;
  memset(&in, 0, sizeof(in));
  in.fd = fd;
  if (latency && expected > 0)
    samples = calloc(expected, sizeof(*samples));
  while (got < expected) {
    unsigned char type = 0;
    unsigned char body[512];
    size_t rem = 0;
    /* 延迟采样不能预读，否则时间戳含进了已经在用户缓冲里的报文。 */
    int packet_rc = latency ? read_packet(fd, &type, body, sizeof(body), &rem)
                            : buf_packet(&in, &type, body, sizeof(body), &rem);
    if (packet_rc != 0)
      break;
    if ((type >> 4) != 3)
      continue;
    if (samples != NULL) {
      uint64_t delta = 0;
      if (publish_latency_ns(type, body, rem, &delta) == 0)
        samples[got] = delta;
    }
    got++;
  }
  unsigned long p99 = 0;
  if (samples != NULL && got > 0) {
    qsort(samples, got, sizeof(*samples), cmp_u64);
    p99 = samples[(got - 1) * 99 / 100];
  }
  if (latency) {
    unsigned long p50 = got > 0 ? samples[(got - 1) / 2] : 0;
    unsigned long p90 = got > 0 ? samples[(got - 1) * 90 / 100] : 0;
    unsigned long pmax = got > 0 ? samples[got - 1] : 0;
    printf("recv count=%lu p50_ns=%lu p90_ns=%lu p99_ns=%lu max_ns=%lu\n", got, p50, p90, p99,
           pmax);
  } else
    printf("recv count=%lu\n", got);
  fflush(stdout);
  free(samples);
  close(fd);
  return got == expected ? 0 : 1;
}

int main(int argc, char** argv)
{
  if (argc >= 2 && strcmp(argv[1], "recv") == 0)
    return run_recv(argc, argv);
  if (argc >= 2 && strcmp(argv[1], "stall-recover") == 0)
    return run_stall_recover(argc, argv);
  /* flood host port topic npub seconds window payload [protocol] [client_prefix] */
  if (argc < 8 || argc > 10) {
    fprintf(stderr,
            "usage: %s host port topic npub seconds window payload [protocol] [client_prefix]\n",
            argv[0]);
    return 2;
  }
  const char *host = argv[1];
  int port = atoi(argv[2]);
  const char *topic = argv[3];
  int npub = atoi(argv[4]);
  int seconds = atoi(argv[5]);
  int window = atoi(argv[6]);
  int payload = atoi(argv[7]);
  int protocol = argc >= 9 ? atoi(argv[8]) : 4;
  const char* prefix = argc >= 10 ? argv[9] : "starve-pub-";
  if (npub < 1 || npub > 32 || seconds < 1 || window < 1 || payload < 1 || port <= 0 ||
      (protocol != 4 && protocol != 5) || prefix[0] == '\0') {
    fprintf(stderr, "bad args\n");
    return 2;
  }
  struct flood_arg *args = calloc((size_t)npub, sizeof(*args));
  pthread_t *ths = calloc((size_t)npub, sizeof(*ths));
  if (!args || !ths)
    return 1;
  for (int i = 0; i < npub; i++) {
    args[i].host = host;
    args[i].port = port;
    args[i].topic = topic;
    args[i].index = i;
    args[i].seconds = seconds;
    args[i].window = window;
    args[i].payload = payload;
    args[i].protocol = protocol;
    args[i].prefix = prefix;
    pthread_create(&ths[i], NULL, flood_one, &args[i]);
  }
  unsigned long sent = 0, acked = 0, acked_ok = 0, acked_quota = 0;
  int rc = 0;
  for (int i = 0; i < npub; i++) {
    pthread_join(ths[i], NULL);
    sent += args[i].sent;
    acked += args[i].acked;
    acked_ok += args[i].acked_ok;
    acked_quota += args[i].acked_quota;
    if (args[i].rc)
      rc = args[i].rc;
  }
  printf("flood sent=%lu acked=%lu acked_ok=%lu acked_quota=%lu rc=%d\n", sent, acked, acked_ok,
         acked_quota, rc);
  free(args);
  free(ths);
  return rc == 0 ? 0 : 1;
}
