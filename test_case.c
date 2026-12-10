#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define CHECK(expr) do {                                                      \
    if (!(expr)) {                                                            \
        int error = errno;                                                   \
        fprintf(stderr, "%s:%d: %s (errno=%d: %s)\n",                          \
                __FILE__, __LINE__, #expr, error, strerror(error));            \
        exit(EXIT_FAILURE);                                                  \
    }                                                                         \
} while (0)

static size_t capacity;

static void expect_result(const char *input, long actual, int error,
                          long expected, int expected_error)
{
    printf("  %s | expected: %ld", input, expected);
    if (expected < 0)
        printf(" (%s)", strerror(expected_error));
    printf(" | actual: %ld", actual);
    if (actual < 0)
        printf(" (errno=%d: %s)", error, strerror(error));
    putchar('\n');
    CHECK(actual == expected && (expected >= 0 || error == expected_error));
}

static void expect_read(int fd, size_t requested, const char *expected)
{
    char out[16] = {0};
    CHECK(requested <= sizeof(out));
    ssize_t actual = read(fd, out, requested);
    int error = errno;
    size_t shown = actual > 0 && (size_t)actual <= sizeof(out) ? (size_t)actual : 0;
    size_t expected_len = strlen(expected);

    printf("  read(%zu bytes) | expected: %zu bytes \"%s\" | actual: %zd bytes \"%.*s\"",
           requested, expected_len, expected, actual, (int)shown, out);
    if (actual < 0)
        printf(" (errno=%d: %s)", error, strerror(error));
    putchar('\n');
    CHECK(actual == (ssize_t)expected_len && memcmp(out, expected, expected_len) == 0);
}

static int open_dev(const char *path, int flags)
{
    int fd = open(path, flags);
    CHECK(fd >= 0);
    return fd;
}

/* Keep fill operations small enough for Linux's read/write size limit. */
static void fill(int fd, size_t bytes, unsigned char value)
{
    unsigned char data[4096];

    memset(data, value, sizeof(data));
    while (bytes) {
        size_t chunk = bytes < sizeof(data) ? bytes : sizeof(data);
        CHECK(write(fd, data, chunk) == (ssize_t)chunk);
        bytes -= chunk;
    }
}

static void consume(int fd, size_t bytes, unsigned char value)
{
    unsigned char data[4096];
    size_t remaining = bytes;

    while (remaining) {
        size_t chunk = remaining < sizeof(data) ? remaining : sizeof(data);
        ssize_t actual = read(fd, data, chunk);
        if (actual != (ssize_t)chunk)
            printf("  read(%zu bytes) | expected: %zu | actual: %zd\n", chunk, chunk, actual);
        CHECK(actual == (ssize_t)chunk);
        for (size_t i = 0; i < chunk; i++) {
            if (data[i] != value)
                printf("  byte %zu | expected: 0x%02x | actual: 0x%02x\n",
                       bytes - remaining + i, value, data[i]);
            CHECK(data[i] == value);
        }
        remaining -= chunk;
    }
    if (bytes)
        printf("  drain | expected: %zu x '%c' | actual: %zu x '%c' (all bytes checked)\n",
               bytes, value, bytes, value);
}

static void check_empty(int fd)
{
    char byte;
    ssize_t actual = read(fd, &byte, 1);
    expect_result("read(1 byte), O_NONBLOCK, writer open; empty ring => EAGAIN",
                  actual, errno, -1, EAGAIN);
}

static void test_devices(void)
{
    int a = open_dev(DEV0, O_RDWR | O_NONBLOCK);
    int b = open_dev(DEV1, O_RDWR | O_NONBLOCK);

    check_empty(a);
    check_empty(b);
    fill(a, capacity, 'A');
    check_empty(b);
    CHECK(write(a, "X", 1) == -1 && errno == EAGAIN);
    fill(b, capacity, 'B');
    CHECK(write(b, "X", 1) == -1 && errno == EAGAIN);
    consume(b, capacity, 'B');
    consume(a, capacity, 'A');
    CHECK(lseek(a, 0, SEEK_SET) == -1 && errno == ESPIPE);
    CHECK(lseek(b, 0, SEEK_CUR) == -1 && errno == ESPIPE);
    close(b);
    close(a);
}

static void test_fifo(void)
{
    const char expected[] = "abcdef";
    int fd = open_dev(DEV0, O_RDWR | O_NONBLOCK);

    fill(fd, capacity - 2, 'X');
    consume(fd, capacity - 2, 'X');
    ssize_t actual = write(fd, expected, 6);
    expect_result("write(6 bytes, \"abcdef\") across ring boundary", actual, errno, 6, 0);
    expect_read(fd, 3, "abc");
    expect_read(fd, 16, "def");
    check_empty(fd);
    close(fd);
}

static void test_eof(void)
{
    int r = open_dev(DEV0, O_RDONLY | O_NONBLOCK);
    int w1 = open_dev(DEV0, O_WRONLY);
    int w2 = open_dev(DEV0, O_WRONLY);

    CHECK(write(w1, "E", 1) == 1);
    close(w1);
    puts("  first writer closed; second writer remains open");
    expect_read(r, 1, "E");
    check_empty(r);
    CHECK(write(w2, "F", 1) == 1);
    close(w2);
    puts("  last writer closed with one byte still buffered");
    expect_read(r, 1, "F");
    expect_read(r, 1, "");
    close(r);
    r = open_dev(DEV1, O_RDONLY);
    puts("  sbpipe1: empty without a writer");
    expect_read(r, 1, "");
    close(r);
}

struct pending_io {
    int fd;
    int ready[2];
    int done[2];
    int writing;
    size_t len;
    char data[64];
    ssize_t result;
    int error;
    pthread_t thread;
};

static void *perform_io(void *arg)
{
    struct pending_io *io = arg;

    CHECK(write(io->ready[1], "R", 1) == 1);
    if (io->writing)
        io->result = write(io->fd, io->data, io->len);
    else
        io->result = read(io->fd, io->data, io->len);
    io->error = errno;
    CHECK(write(io->done[1], "D", 1) == 1);
    return NULL;
}

static void start_io(struct pending_io *io)
{
    char ready;

    memset(io->data, 'W', sizeof(io->data));
    CHECK(pipe(io->ready) == 0 && pipe(io->done) == 0);
    CHECK(pthread_create(&io->thread, NULL, perform_io, io) == 0);
    CHECK(read(io->ready[0], &ready, 1) == 1);
}

static void expect_pending(struct pending_io *io)
{
    struct pollfd done = {.fd = io->done[0], .events = POLLIN};

    int actual = poll(&done, 1, 150);
    printf("  %s(%zu bytes) over 150 ms | expected: pending | actual: %s (poll=%d)\n",
           io->writing ? "write" : "read", io->len,
           actual == 0 ? "pending" : actual > 0 ? "completed" : "poll error", actual);
    CHECK(actual == 0);
}

static void finish_io(struct pending_io *io, ssize_t expected, int error)
{
    struct pollfd done = {.fd = io->done[0], .events = POLLIN};

    CHECK(poll(&done, 1, 2000) == 1 && (done.revents & POLLIN));
    CHECK(pthread_join(io->thread, NULL) == 0);
    expect_result(io->writing ? "blocked write completed" : "blocked read completed",
                  io->result, io->error, expected, error);
    for (int i = 0; i < 2; i++) {
        close(io->ready[i]);
        close(io->done[i]);
    }
}

static void test_block_read(void)
{
    int w = open_dev(DEV0, O_WRONLY);
    int other = open_dev(DEV1, O_RDWR);
    struct pending_io io = {.fd = open_dev(DEV0, O_RDONLY), .len = 1};

    start_io(&io);
    expect_pending(&io);
    puts("  write \"B\" to sbpipe1 while read is waiting on sbpipe0");
    CHECK(write(other, "B", 1) == 1);
    expect_pending(&io);
    puts("  write \"A\" to sbpipe0");
    CHECK(write(w, "A", 1) == 1);
    finish_io(&io, 1, 0);
    printf("  received byte | expected: 'A' | actual: '%c'\n", io.data[0]);
    CHECK(io.data[0] == 'A');
    consume(other, 1, 'B');
    close(other);

    start_io(&io);
    expect_pending(&io);
    puts("  close last writer on empty sbpipe0; read must return 0 (EOF)");
    close(w);
    finish_io(&io, 0, 0);
    close(io.fd);
}

static void test_block_write(void)
{
    int r = open_dev(DEV0, O_RDWR | O_NONBLOCK);
    struct pending_io io = {.fd = open_dev(DEV0, O_WRONLY), .writing = 1, .len = 64};

    fill(r, capacity, 'F');
    start_io(&io);
    expect_pending(&io);
    puts("  reader frees 63 bytes; 64-byte write must still be pending");
    consume(r, 63, 'F');
    expect_pending(&io);
    puts("  reader frees one more byte; 64-byte write can complete");
    consume(r, 1, 'F');
    finish_io(&io, 64, 0);
    consume(r, capacity - 64, 'F');
    consume(r, 64, 'W');
    check_empty(r);
    close(io.fd);
    close(r);
}

static void test_read_requirements(void)
{
    test_block_read();
    test_eof();
}

static void test_fifo_and_devices(void)
{
    test_devices();
    test_fifo();
}

static void test_write_space(void)
{
    unsigned char data[80];
    int fd = open_dev(DEV0, O_RDWR);

    memset(data, 'W', sizeof(data));
    fill(fd, capacity - 7, 'F');
    ssize_t actual = write(fd, data, sizeof(data));
    expect_result("write(80 x 'W'), 7 bytes free", actual, errno, 7, 0);
    consume(fd, capacity - 7, 'F');
    consume(fd, 7, 'W');
    size_t expected = capacity < sizeof(data) ? capacity : sizeof(data);
    actual = write(fd, data, sizeof(data));
    expect_result("write(80 x 'W'), empty ring", actual, errno, (long)expected, 0);
    consume(fd, expected, 'W');
    close(fd);
}

static void test_write_full(void)
{
    int r = open_dev(DEV0, O_RDWR);
    struct pending_io io = {.fd = open_dev(DEV0, O_WRONLY),
                            .writing = 1, .len = 1};

    fill(r, capacity, 'F');
    printf("  full ring: %zu bytes occupied, requesting a 1-byte write\n", capacity);
    start_io(&io);
    expect_pending(&io);
    puts("  reader frees one byte");
    consume(r, 1, 'F');
    finish_io(&io, 1, 0);
    consume(r, capacity - 1, 'F');
    consume(r, 1, 'W');
    close(io.fd);
    close(r);
}

static void test_reader_progress(void)
{
    int w = open_dev(DEV1, O_WRONLY);
    struct pending_io io = {.fd = open_dev(DEV1, O_RDONLY), .len = 1};

    for (char value = 'A'; value <= 'C'; value++) {
        start_io(&io);
        expect_pending(&io);
        CHECK(write(w, &value, 1) == 1);
        finish_io(&io, 1, 0);
        CHECK(io.data[0] == value);
    }
    close(io.fd);
    close(w);
}

static void test_writer_progress(void)
{
    int r = open_dev(DEV1, O_RDWR);
    int other = open_dev(DEV0, O_RDWR);
    struct pending_io io = {.fd = open_dev(DEV1, O_WRONLY),
                            .writing = 1, .len = 64};

    fill(r, capacity, 'F');
    fill(other, 64, 'X');
    start_io(&io);
    expect_pending(&io);
    consume(other, 64, 'X');
    expect_pending(&io);
    consume(r, 64, 'F');
    finish_io(&io, 64, 0);
    consume(r, capacity - 64, 'F');
    consume(r, 64, 'W');
    close(io.fd);
    close(other);
    close(r);
}

static void test_nonblock(void)
{
    unsigned char data[65];
    int fd = open_dev(DEV0, O_RDWR | O_NONBLOCK);

    memset(data, 'W', sizeof(data));
    check_empty(fd);
    fill(fd, capacity - 1, 'F');
    ssize_t actual = write(fd, data, 64);
    expect_result("write(64 bytes), one byte free, O_NONBLOCK => EAGAIN", actual, errno, -1, EAGAIN);
    actual = write(fd, data, 65);
    expect_result("write(65 bytes), one byte free, O_NONBLOCK", actual, errno, 1, 0);
    actual = write(fd, data, 1);
    expect_result("write(1 byte), full ring, O_NONBLOCK => EAGAIN", actual, errno, -1, EAGAIN);
    consume(fd, capacity - 1, 'F');
    consume(fd, 1, 'W');
    check_empty(fd);
    close(fd);
}

static void receive_signal(int sig)
{
    (void)sig;
}

static void test_signal(void)
{
    struct sigaction action = {.sa_handler = receive_signal};
    int control = open_dev(DEV0, O_RDWR | O_NONBLOCK);
    struct pending_io io = {.fd = open_dev(DEV0, O_RDWR), .len = 1};
    int modes[] = {0, 1};

    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        io.writing = modes[i];
        if (io.writing)
            fill(control, capacity, 'F');
        start_io(&io);
        expect_pending(&io);
        printf("  SIGUSR1 interrupts %s; driver -ERESTARTSYS is observed as EINTR\n",
               io.writing ? "write" : "read");
        CHECK(pthread_kill(io.thread, SIGUSR1) == 0);
        finish_io(&io, -1, EINTR);
        if (io.writing)
            consume(control, capacity, 'F');
        check_empty(control);
    }
    close(io.fd);
    close(control);
}

static void test_fault(void)
{
    long page_size = sysconf(_SC_PAGESIZE);
    CHECK(page_size > 0);
    size_t page = (size_t)page_size;
    unsigned char *memory = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int fd = open_dev(DEV0, O_RDWR | O_NONBLOCK);

    CHECK(memory != MAP_FAILED);
    CHECK(mprotect(memory + page, page, PROT_NONE) == 0);
    memset(memory + page - 32, 'X', 32);
    fill(fd, 64, 'R');
    long actual = syscall(SYS_read, fd, memory + page, 64);
    expect_result("read(64 bytes), invalid address => EFAULT", actual, errno, -1, EFAULT);
    actual = syscall(SYS_read, fd, memory + page - 32, 64);
    expect_result("read(64 bytes), last 32 bytes inaccessible => EFAULT", actual, errno, -1, EFAULT);
    consume(fd, 64, 'R');
    actual = syscall(SYS_write, fd, memory + page, 64);
    expect_result("write(64 bytes), invalid address => EFAULT", actual, errno, -1, EFAULT);
    actual = syscall(SYS_write, fd, memory + page - 32, 64);
    expect_result("write(64 bytes), last 32 bytes inaccessible => EFAULT", actual, errno, -1, EFAULT);
    check_empty(fd);
    fill(fd, capacity, 'F');
    actual = write(fd, "W", 1);
    int error = errno;
    consume(fd, capacity, 'F');
    expect_result("write(1 byte), full ring, O_NONBLOCK => EAGAIN", actual, error, -1, EAGAIN);
    CHECK(munmap(memory, 2 * page) == 0);
    close(fd);
}

static void print_poll_mask(short mask)
{
    printf("0x%04x [%s%s%s%s]", (unsigned)(unsigned short)mask,
           mask & POLLIN ? "POLLIN " : "", mask & POLLOUT ? "POLLOUT " : "",
           mask & POLLHUP ? "POLLHUP " : "", mask & POLLERR ? "POLLERR " : "");
}

static void expect_poll(int fd, const char *state, short expected)
{
    struct pollfd p = {.fd = fd, .events = POLLIN | POLLOUT};
    int actual = poll(&p, 1, 0);
    printf("  poll, %s | expected: ", state);
    print_poll_mask(expected);
    printf(" | actual: ");
    print_poll_mask(p.revents);
    printf(" (poll=%d)\n", actual);
    CHECK(actual == (expected != 0) && p.revents == expected);
}

static void test_poll(void)
{
    int fd = open_dev(DEV0, O_RDWR | O_NONBLOCK);
    int other = open_dev(DEV1, O_RDWR | O_NONBLOCK);
    struct pollfd watching[] = {{.fd = fd, .events = POLLIN},
                                {.fd = other, .events = POLLIN}};

    expect_poll(fd, "empty", POLLOUT);
    fill(fd, 1, 'P');
    int actual = poll(watching, 2, 1000);
    printf("  poll(POLLIN), only sbpipe0 has data | expected: 1 ready, sbpipe0=POLLIN, sbpipe1=0"
           " | actual: %d ready, sbpipe0=", actual);
    print_poll_mask(watching[0].revents);
    printf(", sbpipe1=");
    print_poll_mask(watching[1].revents);
    putchar('\n');
    CHECK(actual == 1);
    CHECK(watching[0].revents == POLLIN && watching[1].revents == 0);
    expect_poll(fd, "data and free space", POLLIN | POLLOUT);
    fill(fd, capacity - 1, 'P');
    expect_poll(fd, "full", POLLIN);
    consume(fd, capacity, 'P');
    expect_poll(fd, "after drain", POLLOUT);
    close(other);
    close(fd);
}

enum { WORKERS = 4, WORDS = 8, SEQ_BITS = 22, SEQ_LIMIT = 1 << SEQ_BITS };
struct frame {
    uint64_t words[WORDS];
};

_Static_assert(sizeof(struct frame) == 64, "each frame must be atomic");
_Static_assert(sizeof(unsigned) * 8 >= 32, "bitmap word size");

struct stress {
    pthread_barrier_t start;
    struct timespec deadline;
    _Atomic unsigned *seen[WORKERS];
    unsigned written[WORKERS];
    unsigned batch_size;
    unsigned device_id;
};

struct endpoint {
    struct stress *shared;
    unsigned id;
    int fd;
    uint64_t received;
};

static struct timespec monotonic_now(void)
{
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return ts;
}

static int before(struct timespec a, struct timespec b)
{
    return a.tv_sec < b.tv_sec ||
           (a.tv_sec == b.tv_sec && a.tv_nsec < b.tv_nsec);
}

static void await_start(struct stress *shared)
{
    int result = pthread_barrier_wait(&shared->start);

    CHECK(result == 0 || result == PTHREAD_BARRIER_SERIAL_THREAD);
}

static struct frame make_frame(unsigned device, unsigned writer, unsigned sequence)
{
    struct frame result;

    for (unsigned i = 0; i < WORDS; i++)
        result.words[i] = UINT64_C(0x5342504900000000) |
                          ((uint64_t)device << 28) |
                          ((uint64_t)i << 24) |
                          ((uint64_t)writer << SEQ_BITS) | sequence;
    return result;
}

static void *stress_writer(void *arg)
{
    struct endpoint *end = arg;
    unsigned sequence = 0;

    await_start(end->shared);
    do {
        struct frame frame = make_frame(end->shared->device_id, end->id, sequence);

        CHECK(sequence < SEQ_LIMIT);
        CHECK(write(end->fd, &frame, sizeof(frame)) == sizeof(frame));
        sequence++;
        /* Bound bitmap size even on a fast machine. */
        if (!end->shared->batch_size && sequence % 64 == 0) {
            const struct timespec pause = {.tv_nsec = 2000000};
            CHECK(nanosleep(&pause, NULL) == 0);
        }
    } while (end->shared->batch_size ? sequence < end->shared->batch_size :
             before(monotonic_now(), end->shared->deadline));

    end->shared->written[end->id] = sequence;
    close(end->fd);
    return NULL;
}

static void *stress_reader(void *arg)
{
    struct endpoint *end = arg;
    struct frame actual;
    ssize_t bytes;

    await_start(end->shared);
    while ((bytes = read(end->fd, &actual, sizeof(actual))) != 0) {
        CHECK(bytes == sizeof(actual));
        unsigned writer = (actual.words[0] >> SEQ_BITS) & (WORKERS - 1);
        unsigned sequence = actual.words[0] & (SEQ_LIMIT - 1);
        struct frame expected = make_frame(end->shared->device_id, writer, sequence);
        unsigned bit = 1U << (sequence % 32);

        CHECK(memcmp(&actual, &expected, sizeof(actual)) == 0);
        CHECK(!(atomic_fetch_or_explicit(&end->shared->seen[writer][sequence / 32],
                                         bit, memory_order_relaxed) & bit));
        end->received++;
    }

    close(end->fd);
    return NULL;
}

static void run_integrity(unsigned device, unsigned writers_count,
                          unsigned readers_count, unsigned batch_size)
{
    const char *path = device == 0 ? DEV0 : DEV1;
    struct stress shared = {.batch_size = batch_size, .device_id = device};
    struct endpoint writers[WORKERS], readers[WORKERS];
    pthread_t wt[WORKERS], rt[WORKERS];
    int guard = open_dev(path, O_WRONLY);
    uint64_t written = 0, received = 0;

    CHECK(pthread_barrier_init(&shared.start, NULL, writers_count + readers_count + 1) == 0);
    for (unsigned i = 0; i < WORKERS; i++) {
        shared.seen[i] = malloc((SEQ_LIMIT / 32) * sizeof(*shared.seen[i]));
        CHECK(shared.seen[i] != NULL);
        for (unsigned j = 0; j < SEQ_LIMIT / 32; j++)
            atomic_init(&shared.seen[i][j], 0);
    }
    for (unsigned i = 0; i < writers_count; i++) {
        writers[i] = (struct endpoint){&shared, i, open_dev(path, O_WRONLY), 0};
        CHECK(pthread_create(&wt[i], NULL, stress_writer, &writers[i]) == 0);
    }
    for (unsigned i = 0; i < readers_count; i++) {
        readers[i] = (struct endpoint){&shared, i, open_dev(path, O_RDONLY), 0};
        CHECK(pthread_create(&rt[i], NULL, stress_reader, &readers[i]) == 0);
    }

    struct timespec started = monotonic_now();
    shared.deadline = started;
    shared.deadline.tv_sec += 60;
    await_start(&shared);

    for (unsigned i = 0; i < writers_count; i++)
        CHECK(pthread_join(wt[i], NULL) == 0);
    close(guard);
    for (unsigned i = 0; i < readers_count; i++)
        CHECK(pthread_join(rt[i], NULL) == 0);

    struct timespec ended = monotonic_now();
    if (!batch_size)
        CHECK(!before(ended, shared.deadline));
    for (unsigned i = 0; i < writers_count; i++) {
        CHECK(shared.written[i] > 0);
        if (batch_size)
            CHECK(shared.written[i] == batch_size);
        for (unsigned j = 0; j < shared.written[i]; j++)
            CHECK(atomic_load_explicit(&shared.seen[i][j / 32], memory_order_relaxed) &
                  (1U << (j % 32)));
        written += shared.written[i];
        printf("  %s writer[%u]=%u frames\n", path, i, shared.written[i]);
    }
    for (unsigned i = 0; i < readers_count; i++) {
        if (!batch_size)
            CHECK(readers[i].received > 0);
        received += readers[i].received;
        printf("  %s reader[%u]=%llu frames\n", path, i,
               (unsigned long long)readers[i].received);
    }
    for (unsigned i = 0; i < WORKERS; i++)
        free(shared.seen[i]);
    CHECK(received == written);
    printf("  %s: %.3f s, %llu frames x %zu bytes verified\n", path,
           (double)(ended.tv_sec - started.tv_sec) +
           (ended.tv_nsec - started.tv_nsec) / 1e9,
           (unsigned long long)received, sizeof(struct frame));
    CHECK(pthread_barrier_destroy(&shared.start) == 0);
}

static void test_multiple_writers(void)
{
    run_integrity(0, 4, 1, 2048);
}

static void test_multiple_readers(void)
{
    run_integrity(1, 1, 4, 8192);
}

static void test_stress_one(void)
{
    run_integrity(0, WORKERS, WORKERS, 0);
}

static void *stress_other_device(void *unused)
{
    (void)unused;
    run_integrity(1, WORKERS, WORKERS, 0);
    return NULL;
}

static void test_stress_both(void)
{
    pthread_t other;

    CHECK(pthread_create(&other, NULL, stress_other_device, NULL) == 0);
    run_integrity(0, WORKERS, WORKERS, 0);
    CHECK(pthread_join(other, NULL) == 0);
}

static void test_unload(void)
{
    int a = open_dev(DEV0, O_RDONLY);
    int b = open_dev(DEV1, O_WRONLY);
    const char *paths[] = {DEV0, DEV1, "/sys/module/sbpipe"};

    for (int open_files = 2; open_files > 0; open_files--) {
        long actual = syscall(SYS_delete_module, "sbpipe", O_NONBLOCK);
        int error = errno;
        printf("  unload with %d open file(s) | expected: -1 (EBUSY/EWOULDBLOCK)"
               " | actual: %ld", open_files, actual);
        if (actual < 0)
            printf(" (errno=%d: %s)", error, strerror(error));
        putchar('\n');
        CHECK(actual == -1 && (error == EWOULDBLOCK || error == EBUSY));
        close(open_files == 2 ? a : b);
    }
    long actual = syscall(SYS_delete_module, "sbpipe", O_NONBLOCK);
    expect_result("unload after closing the last file", actual, errno, 0, 0);
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        actual = access(paths[i], F_OK);
        int error = errno;
        printf("  %s: ", paths[i]);
        expect_result("check absence => ENOENT", actual, error, -1, ENOENT);
    }
}

struct test_case {
    const char *id;
    const char *description;
    void (*run)(void);
    unsigned timeout;
};

static const struct test_case unload_case = {
    "T10", "module held by open files and removed after last close", test_unload, 10
};

static const struct test_case cases[] = {
    {"T01", "FIFO, short read, wraparound and independent devices", test_fifo_and_devices, 15},
    {"T02", "empty read with writers, final close and EOF", test_read_requirements, 10},
    {"T03", "write uses all available space", test_write_space, 10},
    {"T04", "full buffer blocks a writer until space is freed", test_write_full, 10},
    {"T05", "blocked atomic write waits for all 64 bytes of space", test_block_write, 10},
    {"T06", "nonblocking reads/writes and partial write above 64 bytes", test_nonblock, 15},
    {"T07", "signals interrupt blocked read and write", test_signal, 15},
    {"T08", "EFAULT leaves the ring unchanged, including partial user copies", test_fault, 15},
    {"T09", "poll readiness for empty, partial and full buffers", test_poll, 15},
    {"T11", "four producers, one consumer: every record exactly once", test_multiple_writers, 20},
    {"T12", "one producer, four consumers: every record exactly once", test_multiple_readers, 20},
    {"T13", "reader wait allows the writer to acquire the device lock", test_reader_progress, 10},
    {"T14", "writer wait allows the reader to acquire the device lock", test_writer_progress, 10},
    {"T15", "sbpipe0: 4 writers and 4 readers for at least 60 seconds", test_stress_one, 100},
    {"T16", "both devices concurrently: 4 writers and 4 readers each for 60 seconds", test_stress_both, 105},
    {"T17", "negative control: repeat T08 on the alternate module", test_fault, 15},
};

static int run_case(const struct test_case *test)
{
    int status;
    pid_t child;

    printf("[%s] %s\n", test->id, test->description);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        alarm(test->timeout);
        test->run();
        _exit(EXIT_SUCCESS);
    }
    CHECK(waitpid(child, &status, 0) == child);
    if (WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS) {
        printf("[%s] PASS\n", test->id);
        return 0;
    }
    if (WIFSIGNALED(status))
        printf("[%s] FAIL (signal %d%s)\n", test->id, WTERMSIG(status),
               WTERMSIG(status) == SIGALRM ? ", timeout" : "");
    else
        printf("[%s] FAIL (exit %d)\n", test->id, WEXITSTATUS(status));
    return 1;
}

int main(int argc, char **argv)
{
    int failures = 0, selected = 0;
    unsigned configured;

    if (argc > 2) {
        fprintf(stderr, "Usage: %s [test-id]\n", argv[0]);
        return 2;
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    FILE *parameter = fopen("/sys/module/sbpipe/parameters/capacity", "r");
    CHECK(parameter != NULL);
    CHECK(fscanf(parameter, "%u", &configured) == 1 && configured >= 64);
    CHECK(fclose(parameter) == 0);
    capacity = configured;
    printf("capacity=%zu bytes per device\n", capacity);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (argc == 2 && strcmp(argv[1], cases[i].id) != 0)
            continue;
        if (argc == 1 && strcmp(cases[i].id, "T17") == 0)
            continue;
        selected++;
        failures += run_case(&cases[i]);
    }
    if (argc == 1 || strcmp(argv[1], unload_case.id) == 0) {
        if (argc == 1)
            puts("[T10] deferred until all cases that use the devices are finished");
        selected++;
        failures += run_case(&unload_case);
    }
    if (!selected) {
        fprintf(stderr, "Unknown test ID: %s\n", argv[1]);
        return 2;
    }
    printf("Summary: %d/%d passed\n", selected - failures, selected);
    return failures != 0;
}
