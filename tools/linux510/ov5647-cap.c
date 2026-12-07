/*
 * OV5647 RAW10 capture on the E850-96, vendor Linux 5.10 with the Pablo
 * raw-capture patch. Build: cc -std=c11 -O2 -Wall -Wextra ov5647-cap.c -o ov5647-cap
 * Run: sudo ./ov5647-cap  (example answers: 1, then /tmp/lens)
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <err.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { WIDTH = 640, HEIGHT = 480, LEADERS = 16, CAPTURES = 4, PLANES = 2 };
enum { SENSOR_STREAM = 0x009a100e, SENSOR_SIZE = 0x009a1045 };
enum { FRONT_SS1 = (1 << 16) | (2 << 8) | 1, SS1_ID = 2, SS1_VC0_ID = 114 };

struct plane {
    int fd;
    uint32_t length;             /* The length advertised to V4L2. */
    size_t capacity;             /* The actual DMA allocation, with driver headroom. */
    unsigned char *memory;
};

struct queue {
    const char *device;
    enum v4l2_buf_type type;
    int fd;
    unsigned count;
    struct plane buffers[LEADERS][PLANES];
    bool streaming;
};

static struct queue leader = { .device = "/dev/video102", .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .fd = -1 };
static struct queue camera = { .device = "/dev/video214", .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .fd = -1 };
static bool sensor_running;
static volatile sig_atomic_t interrupted;
static unsigned char marker[4096];

/* Per-frame metadata layout used by this build of Samsung's Pablo driver. */
struct pablo_node {
    uint32_t id, request, input_crop[4], output_crop[4], pixel_format, pixel_bits;
};
enum { NODE_GROUP = 0x58, SHOT_MAGIC_OFFSET = 0xb38 + 0xbc98 };
_Static_assert(sizeof(struct pablo_node) == 0x30, "Pablo node layout");

static void fill_shot(unsigned index)
{
    unsigned char *meta = leader.buffers[index][1].memory;
    uint32_t magic = 0x92345678;
    struct pablo_node node = {
        .id = SS1_ID, .request = 1,
        .input_crop = {0, 0, WIDTH, HEIGHT}, .output_crop = {0, 0, WIDTH, HEIGHT},
        .pixel_format = V4L2_PIX_FMT_SBGGR10, .pixel_bits = 10
    };
    memcpy(meta + SHOT_MAGIC_OFFSET, &magic, sizeof(magic));
    memcpy(meta + NODE_GROUP, &node, sizeof(node));
    node.id = SS1_VC0_ID;
    memcpy(meta + NODE_GROUP + sizeof(node), &node, sizeof(node));
}

static void checked_ioctl(int fd, unsigned long command, void *arg, const char *operation)
{
    if (ioctl(fd, command, arg) < 0)
        err(EXIT_FAILURE, "%s", operation);
}

static void set_control(uint32_t id, int value)
{
    struct v4l2_control ctrl = { .id = id, .value = value };
    checked_ioctl(leader.fd, VIDIOC_S_CTRL, &ctrl, "VIDIOC_S_CTRL");
}

static void configure(struct queue *q, int input)
{
    q->fd = open(q->device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (q->fd < 0)
        err(EXIT_FAILURE, "open %s", q->device);
    checked_ioctl(q->fd, VIDIOC_S_INPUT, &input, "VIDIOC_S_INPUT");
    if (q == &leader)
        set_control(SENSOR_SIZE, (WIDTH << 16) | HEIGHT);

    struct v4l2_format fmt = { .type = q->type };
    fmt.fmt.pix_mp.width = WIDTH;
    fmt.fmt.pix_mp.height = HEIGHT;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_SBGGR10;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    checked_ioctl(q->fd, VIDIOC_S_FMT, &fmt, "VIDIOC_S_FMT");
}

static void allocate_buffers(struct queue *q, unsigned count, int heap)
{
    struct v4l2_requestbuffers req = { .type = q->type, .memory = V4L2_MEMORY_DMABUF, .count = count };
    checked_ioctl(q->fd, VIDIOC_REQBUFS, &req, "VIDIOC_REQBUFS");
    if (req.count == 0 || req.count > count)
        errx(EXIT_FAILURE, "%s: unexpected buffer count %u", q->device, req.count);
    q->count = req.count;

    struct v4l2_plane layout[VIDEO_MAX_PLANES] = {0};
    struct v4l2_buffer probe = { .type = q->type, .memory = V4L2_MEMORY_DMABUF,
                                 .m.planes = layout, .length = VIDEO_MAX_PLANES };
    checked_ioctl(q->fd, VIDIOC_QUERYBUF, &probe, "VIDIOC_QUERYBUF");
    if (probe.length != PLANES)
        errx(EXIT_FAILURE, "%s: expected image and metadata planes", q->device);

    for (unsigned i = 0; i < q->count; i++) {
        for (unsigned p = 0; p < PLANES; p++) {
            struct plane *plane = &q->buffers[i][p];
            plane->length = layout[p].length;
            /* VC0 reports packed RAW10 size. This receiver writes 16-bit words.
             * Keep the same 2x headroom as the board's tested Python capture. */
            plane->capacity = (size_t)plane->length * 2;
            if ((p == 0 && plane->capacity < WIDTH * HEIGHT * 2) ||
                (p == 1 && plane->capacity < SHOT_MAGIC_OFFSET + sizeof(uint32_t)))
                errx(EXIT_FAILURE, "%s: plane %u too small for this driver", q->device, p);
            struct dma_heap_allocation_data alloc = {
                .len = plane->capacity, .fd_flags = O_RDWR | O_CLOEXEC
            };
            checked_ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc, "DMA_HEAP_IOCTL_ALLOC");
            plane->fd = (int)alloc.fd;
            plane->memory = mmap(NULL, plane->capacity, PROT_READ | PROT_WRITE, MAP_SHARED, plane->fd, 0);
            if (plane->memory == MAP_FAILED)
                err(EXIT_FAILURE, "mmap DMA buffer");
        }
    }
}

static void enqueue(struct queue *q, unsigned index)
{
    struct v4l2_plane planes[PLANES] = {0};
    struct v4l2_buffer buf = { .type = q->type, .memory = V4L2_MEMORY_DMABUF,
                               .index = index, .length = PLANES, .m.planes = planes };
    if (q == &leader)
        fill_shot(index);        /* Pablo clears the request after some completions. */
    else
        memcpy(q->buffers[index][0].memory, marker, sizeof(marker));
    for (unsigned p = 0; p < PLANES; p++) {
        planes[p].m.fd = q->buffers[index][p].fd;
        planes[p].length = planes[p].bytesused = q->buffers[index][p].length;
    }
    checked_ioctl(q->fd, VIDIOC_QBUF, &buf, "VIDIOC_QBUF");
}

static int dequeue(struct queue *q)
{
    struct v4l2_plane planes[PLANES] = {0};
    struct v4l2_buffer buf = { .type = q->type, .memory = V4L2_MEMORY_DMABUF,
                               .length = PLANES, .m.planes = planes };
    if (ioctl(q->fd, VIDIOC_DQBUF, &buf) < 0) {
        if (errno == EAGAIN)
            return -1;
        err(EXIT_FAILURE, "VIDIOC_DQBUF on %s", q->device);
    }
    if (buf.index >= q->count || (buf.flags & V4L2_BUF_FLAG_ERROR))
        errx(EXIT_FAILURE, "%s: invalid completed buffer %u (flags %#x)", q->device, buf.index, buf.flags);
    return (int)buf.index;
}

/* The board sends verbose per-frame kernel messages over a slow serial console.
 * Save and restore its settings, as ov5647-cap.py does. */
struct setting { const char *path, *quiet; char saved[80]; bool changed; };
static struct setting console[] = {
    { .path = "/sys/module/printk/parameters/ignore_loglevel", .quiet = "N" },
    { .path = "/proc/sys/kernel/printk", .quiet = "1" }
};

static bool write_setting(const char *path, const char *value)
{
    FILE *f = fopen(path, "w");
    if (!f) return false;
    int rc = fputs(value, f);
    return fclose(f) == 0 && rc >= 0;
}

static void quiet_console(void)
{
    for (size_t i = 0; i < sizeof(console)/sizeof(console[0]); i++) {
        struct setting *s = &console[i];
        FILE *f = fopen(s->path, "r");
        /* Writing just the first printk field preserves the three other levels. */
        if (!f || fscanf(f, "%79s", s->saved) != 1)
            errx(EXIT_FAILURE, "cannot read %s", s->path);
        fclose(f);
        if (!write_setting(s->path, s->quiet))
            err(EXIT_FAILURE, "write %s", s->path);
        s->changed = true;
    }
}

static void stop_capture(void)
{
    struct v4l2_control off = { .id = SENSOR_STREAM, .value = 0 };
    if (sensor_running && ioctl(leader.fd, VIDIOC_S_CTRL, &off) < 0)
        warn("stop sensor");
    struct queue *queues[] = { &leader, &camera };
    for (unsigned i = 0; i < 2; i++) {
        struct queue *q = queues[i];
        if (q->streaming && ioctl(q->fd, VIDIOC_STREAMOFF, &q->type) < 0)
            warn("STREAMOFF %s", q->device);
    }
    for (size_t i = 0; i < sizeof(console)/sizeof(console[0]); i++)
        if (console[i].changed && !write_setting(console[i].path, console[i].saved))
            warn("restore %s", console[i].path);
    /* This is a single-run program. Process exit closes fds and unmaps the DMA buffers. */
}

static void start_capture(void)
{
    int heap = open("/dev/dma_heap/system-uncached", O_RDWR | O_CLOEXEC);
    if (heap < 0) err(EXIT_FAILURE, "open DMA heap (run on the E850 with sudo)");
    configure(&leader, FRONT_SS1);
    configure(&camera, 0);
    allocate_buffers(&leader, LEADERS, heap);
    allocate_buffers(&camera, CAPTURES, heap);
    close(heap);

    /* Board-specific order: start both queues, queue buffers, then start the sensor. */
    checked_ioctl(camera.fd, VIDIOC_STREAMON, &camera.type, "STREAMON capture");
    camera.streaming = true;
    checked_ioctl(leader.fd, VIDIOC_STREAMON, &leader.type, "STREAMON leader");
    leader.streaming = true;
    for (unsigned i = 0; i < camera.count; i++) enqueue(&camera, i);
    for (unsigned i = 0; i < leader.count; i++) enqueue(&leader, i);
    set_control(SENSOR_STREAM, 1);
    sensor_running = true;
}

static void save_frame(const char *prefix, int number, unsigned index)
{
    const struct plane *image = &camera.buffers[index][0];
    if (memcmp(image->memory, marker, sizeof(marker)) == 0)
        errx(EXIT_FAILURE, "VC0 returned an untouched buffer");
    char path[PATH_MAX], temp[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s_%d.raw", prefix, number) >= (int)sizeof(path) ||
        snprintf(temp, sizeof(temp), "%s.XXXXXX", path) >= (int)sizeof(temp))
        errx(EXIT_FAILURE, "output path too long");
    int fd = mkstemp(temp);
    if (fd < 0) err(EXIT_FAILURE, "create file beside %s", path);
    mode_t mask = umask(0);
    umask(mask);
    FILE *out = fdopen(fd, "wb");
    /* Keep the Python file layout: image payload first, then DMA headroom. */
    bool ok = out && fchmod(fd, 0666 & ~mask) == 0 &&
              fwrite(image->memory, 1, image->capacity, out) == image->capacity;
    if (out && fclose(out) != 0) ok = false;
    if (!ok || rename(temp, path) < 0) {
        int cause = errno;
        unlink(temp);
        errx(EXIT_FAILURE, "save %s: %s", path, strerror(cause));
    }
    printf("Saved %s (%ux%u RAW10, %zu bytes)\n", path, WIDTH, HEIGHT, image->capacity);
}

static int64_t now_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) err(EXIT_FAILURE, "clock_gettime");
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void capture_frames(int count, const char *prefix)
{
    struct pollfd fds[] = { {camera.fd, POLLIN, 0}, {leader.fd, POLLOUT, 0} };
    int64_t deadline = now_ms() + 3000;
    for (int saved = 0; saved < count && !interrupted;) {
        if (now_ms() >= deadline) errx(EXIT_FAILURE, "timed out waiting for VC0 frame %d", saved);
        if (poll(fds, 2, 200) < 0) {
            if (errno == EINTR) continue;
            err(EXIT_FAILURE, "poll camera");
        }
        if ((fds[0].revents | fds[1].revents) & (POLLERR | POLLHUP | POLLNVAL))
            errx(EXIT_FAILURE, "camera poll error: VC0 %#x, leader %#x", fds[0].revents, fds[1].revents);
        if (fds[1].revents & POLLOUT) {
            int index = dequeue(&leader);
            if (index >= 0) enqueue(&leader, (unsigned)index);
        }
        if (fds[0].revents & POLLIN) {
            int index = dequeue(&camera);
            if (index < 0) continue;
            save_frame(prefix, saved, (unsigned)index);
            enqueue(&camera, (unsigned)index);
            saved++;
            deadline = now_ms() + 3000;
        }
    }
}

static void handle_signal(int sig) { interrupted = sig; }

int main(void)
{
    char input[32], prefix[1024], *end;
    printf("Number of frames (e.g. 1): ");
    fflush(stdout);
    if (scanf("%31s", input) != 1) errx(EXIT_FAILURE, "expected a frame count");
    errno = 0;
    long count = strtol(input, &end, 10);
    if (errno || *end || count < 1 || count > INT_MAX)
        errx(EXIT_FAILURE, "enter a positive frame count");
    printf("Output prefix (e.g. /tmp/lens): ");
    fflush(stdout);
    if (scanf(" %1023[^\n]", prefix) != 1) errx(EXIT_FAILURE, "expected an output prefix");
    int tail = getchar();
    if (tail != '\n' && tail != EOF) errx(EXIT_FAILURE, "output prefix too long");

    struct sigaction action = { .sa_handler = handle_signal };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL))
        err(EXIT_FAILURE, "set signal handlers");
    if (atexit(stop_capture) != 0) errx(EXIT_FAILURE, "cannot register camera cleanup");
    memset(marker, 0x5a, sizeof(marker));
    quiet_console();
    start_capture();
    capture_frames((int)count, prefix);
    return interrupted ? 128 + interrupted : 0;
}
