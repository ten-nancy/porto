#include <fcntl.h>
#include <linux/fuse.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(condition)                                              \
    do {                                                              \
        if (!(condition)) {                                           \
            fprintf(stderr, "%s: %s\n", #condition, strerror(errno)); \
            exit(EXIT_FAILURE);                                       \
        }                                                             \
    } while (false)

static const char *MountPoint = "/run/porto-fuse-test";

static void Report(const char *message) {
    puts(message);
    CHECK(!fflush(stdout));
}

static int OpenControl() {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    CHECK(!pthread_sigmask(SIG_BLOCK, &mask, nullptr));
    int fd = signalfd(-1, &mask, SFD_CLOEXEC);
    CHECK(fd >= 0);
    return fd;
}

static unsigned ReadControl(int fd) {
    signalfd_siginfo info;
    CHECK(read(fd, &info, sizeof(info)) == static_cast<ssize_t>(sizeof(info)));
    return info.ssi_signo;
}

static int MountFuse() {
    CHECK(!mkdir(MountPoint, 0755) || errno == EEXIST);
    int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    char options[128];
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=%u,group_id=%u", fd, getuid(), getgid());
    CHECK(!mount("porto-test-fuse", MountPoint, "fuse", MS_NOSUID | MS_NODEV, options));
    return fd;
}

static const fuse_in_header *ReadRequest(int fd, char (&buffer)[FUSE_MIN_READ_BUFFER]) {
    ssize_t size;
    do {
        size = read(fd, buffer, sizeof(buffer));
    } while (size < 0 && errno == EINTR);
    CHECK(size >= static_cast<ssize_t>(sizeof(fuse_in_header)));
    auto request = reinterpret_cast<const fuse_in_header *>(buffer);
    CHECK(request->len == static_cast<size_t>(size));
    return request;
}

static void WriteReply(int fd, const void *reply, size_t size) {
    ssize_t written;
    do {
        written = write(fd, reply, size);
    } while (written < 0 && errno == EINTR);
    CHECK(written == static_cast<ssize_t>(size));
}

static void InitFuse(int fd) {
    alignas(fuse_in_header) char buffer[FUSE_MIN_READ_BUFFER];
    auto request = ReadRequest(fd, buffer);
    CHECK(request->opcode == FUSE_INIT && request->len >= sizeof(fuse_in_header) + 16);
    auto input = reinterpret_cast<const fuse_init_in *>(request + 1);
    CHECK(input->major == FUSE_KERNEL_VERSION);
    struct {
        fuse_out_header Header;
        fuse_init_out Init;
    } reply{};
    reply.Header.len = sizeof(reply);
    reply.Header.unique = request->unique;
    reply.Init.major = FUSE_KERNEL_VERSION;
    reply.Init.minor = std::min(input->minor, static_cast<unsigned>(FUSE_KERNEL_MINOR_VERSION));
    reply.Init.max_write = 4096;
    reply.Init.time_gran = 1;
    WriteReply(fd, &reply, sizeof(reply));
}

static void ReplyAttr(int fd, uint64_t unique) {
    struct {
        fuse_out_header Header;
        fuse_attr_out Attr;
    } reply{};
    reply.Header.len = sizeof(reply);
    reply.Header.unique = unique;
    reply.Attr.attr.ino = FUSE_ROOT_ID;
    reply.Attr.attr.mode = S_IFDIR | 0755;
    reply.Attr.attr.nlink = 2;
    reply.Attr.attr.uid = getuid();
    reply.Attr.attr.gid = getgid();
    WriteReply(fd, &reply, sizeof(reply));
}

static void ReplyUnsupported(int fd, const fuse_in_header &request) {
    if (request.opcode == FUSE_FORGET || request.opcode == FUSE_BATCH_FORGET)
        return;
    fuse_out_header reply{sizeof(reply), -ENOSYS, request.unique};
    WriteReply(fd, &reply, sizeof(reply));
}

static void CheckMount(int fd, bool hang) {
    pid_t client = fork();
    CHECK(client >= 0);
    if (!client) {
        CHECK(!close(fd));
        struct stat st;
        CHECK(!stat(MountPoint, &st));
        _exit(EXIT_SUCCESS);
    }
    alignas(fuse_in_header) char buffer[FUSE_MIN_READ_BUFFER];
    auto request = ReadRequest(fd, buffer);
    while (request->opcode != FUSE_GETATTR) {
        ReplyUnsupported(fd, *request);
        request = ReadRequest(fd, buffer);
    }
    if (!hang) {
        ReplyAttr(fd, request->unique);
        int status;
        CHECK(waitpid(client, &status, 0) == client);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS);
    }
    Report("ready");
    while (hang)
        pause();
}

static void Serve(int fd, int control) {
    uint64_t held = 0;
    bool hold = false;
    pollfd events[] = {{fd, POLLIN, 0}, {control, POLLIN, 0}};
    alignas(fuse_in_header) char buffer[FUSE_MIN_READ_BUFFER];
    for (;;) {
        if (poll(events, 2, -1) < 0) {
            CHECK(errno == EINTR);
            continue;
        }
        if (events[1].revents) {
            switch (ReadControl(control)) {
            case SIGUSR1:
                CHECK(!held);
                hold = true;
                Report("armed");
                break;
            case SIGUSR2:
                if (held)
                    ReplyAttr(fd, held);
                held = 0;
                hold = false;
                Report("released");
                break;
            }
        }
        if (!events[0].revents)
            continue;
        auto request = ReadRequest(fd, buffer);
        if (request->opcode != FUSE_GETATTR)
            ReplyUnsupported(fd, *request);
        else if (hold) {
            held = request->unique;
            hold = false;
            Report("held");
        } else
            ReplyAttr(fd, request->unique);
    }
}

static void Consume(int control, const char *path) {
    int fd = open(path, O_PATH | O_CLOEXEC);
    CHECK(fd >= 0);
    Report("ready");
    CHECK(ReadControl(control) == SIGUSR1);
    struct stat st;
    if (fstat(fd, &st)) {
        CHECK(errno == ECONNABORTED);
        CHECK(fstat(fd, &st) < 0 && errno == ENOTCONN);
        Report("disconnected");
    } else
        Report("connected");
    for (;;)
        pause();
}

int main(int argc, char **argv) {
    CHECK(argc >= 2);
    int control = OpenControl();
    if (!strcmp(argv[1], "consumer")) {
        CHECK(argc == 3);
        Consume(control, argv[2]);
        return EXIT_SUCCESS;
    }
    CHECK((argc == 2 || argc == 3) && (!strcmp(argv[1], "normal") || !strcmp(argv[1], "hang")));
    if (argc == 3)
        MountPoint = argv[2];
    int fd = MountFuse();
    InitFuse(fd);
    CheckMount(fd, !strcmp(argv[1], "hang"));
    Serve(fd, control);
    return EXIT_SUCCESS;
}
