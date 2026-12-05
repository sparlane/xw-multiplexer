/*
 * test_viewer_uid: only the server's user may attach a viewer.
 *
 * The viewer socket is created owner-only, so another user normally can't
 * reach it at all.  This checks the second line of defence: with the socket
 * (and its directory) made reachable by everyone, a process running as
 * another user is still refused (closed without HELLO), and the owner can
 * still attach.  Changing user needs root: the test is skipped otherwise.
 *
 * Usage: test_viewer_uid <viewer-socket-path>
 */
#define TEST_NAME "test_viewer_uid"
#include "harness.hpp"

#include <fcntl.h>
#include <grp.h>
#include <libgen.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>

static constexpr uid_t NOBODY = 65534;

// In a child running as `nobody`: 0 if refused (EOF, no HELLO), 1 if the
// server talked, 2 if it couldn't even connect.  The child reaches the
// socket through dir_fd (opened by root), so private ancestor directories
// don't get in the way.
static int connect_as_nobody(int dir_fd, const char *name)
{
    pid_t pid = fork();
    if (pid == 0) {
        if (setgroups(0, nullptr) < 0 || setgid(NOBODY) < 0 || setuid(NOBODY) < 0) _exit(3);
        int         fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "/proc/self/fd/%d/%s", dir_fd, name);
        if (connect(fd, (sockaddr *)&addr, sizeof(addr)) < 0) _exit(2);
        xwm_msg_header h;
        _exit(harness_read_full(fd, &h, sizeof(h), now_ms() + 2000) ? 1 : 0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 4;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <viewer-socket>\n", argv[0]);
        return 2;
    }
    if (geteuid() != 0) {
        printf(TEST_NAME ": SKIP (needs root to connect as another user)\n");
        return 0;
    }
    const char *path = argv[1];
    std::string dir_copy(path), base_copy(path);
    const char *dir    = dirname(dir_copy.data());
    const char *name   = basename(base_copy.data());
    int         dir_fd = open(dir, O_PATH | O_DIRECTORY); // inherited by the child

    struct stat sock_st {
    }, dir_st{};
    CHECK(stat(path, &sock_st) == 0 && stat(dir, &dir_st) == 0, "stat socket and directory");
    CHECK((sock_st.st_mode & 0077) == 0, "socket mode %o is not owner-only",
          sock_st.st_mode & 0777);

    // Open the way to everyone, as a careless setup might.
    chmod(dir, (dir_st.st_mode & 0777) | 0011);
    chmod(path, 0777);
    int r = connect_as_nobody(dir_fd, name);
    chmod(path, sock_st.st_mode & 0777);
    chmod(dir, dir_st.st_mode & 0777);
    CHECK(r == 0, "another user's viewer: %s",
          r == 1   ? "the server answered"
          : r == 2 ? "couldn't connect even with the socket open"
                   : "child failed");

    close(dir_fd);

    // The owner still gets in.
    Viewer v;
    CHECK(viewer_connect(&v, path), "owner's viewer refused");
    viewer_close(&v);

    if (failures) return 1;
    printf(TEST_NAME ": OK\n");
    return 0;
}
