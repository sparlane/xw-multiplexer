#include "runner.hpp"
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>

extern char **environ;

// Variables replaced in the program's environment, so it can't end up on
// the display the server itself was started from.
static const char *const forced_env[][2] = {
    {"XDG_SESSION_TYPE", "wayland"}, {"GDK_BACKEND", "wayland"},
    {"QT_QPA_PLATFORM", "wayland"},  {"SDL_VIDEODRIVER", "wayland"},
    {"MOZ_ENABLE_WAYLAND", "1"},     {"ELECTRON_OZONE_PLATFORM_HINT", "wayland"},
};
static const char *const removed_env[] = {"DISPLAY", "WAYLAND_SOCKET", "WAYLAND_DISPLAY"};

static bool env_named(const char *entry, const char *name)
{
    size_t n = strlen(name);
    return strncmp(entry, name, n) == 0 && entry[n] == '=';
}

int runner_spawn(const std::string &wayland_display, const std::vector<std::string> &argv,
                 pid_t *pid)
{
    if (argv.empty() || argv[0].empty()) return EINVAL;

    // Everything is built before posix_spawn: nothing runs in the child
    // but the exec.
    std::vector<std::string> env;
    for (char **e = environ; e && *e; ++e) {
        bool drop = false;
        for (const char *name : removed_env) drop = drop || env_named(*e, name);
        for (const auto &kv : forced_env) drop = drop || env_named(*e, kv[0]);
        if (!drop) env.emplace_back(*e);
    }
    env.push_back("WAYLAND_DISPLAY=" + wayland_display);
    for (const auto &kv : forced_env) env.push_back(std::string(kv[0]) + "=" + kv[1]);

    std::vector<char *> envp, args;
    for (auto &s : env) envp.push_back(s.data());
    envp.push_back(nullptr);
    std::vector<std::string> argcopy(argv);
    for (auto &s : argcopy) args.push_back(s.data());
    args.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawnattr_t          attr;
    int                        err = posix_spawn_file_actions_init(&fa);
    if (err) return err;
    err = posix_spawnattr_init(&attr);
    if (err) {
        posix_spawn_file_actions_destroy(&fa);
        return err;
    }

    // The server ignores SIGPIPE and SIGCHLD (exec keeps ignored signals)
    // and handles SIGTERM/SIGINT; the program starts with the defaults.
    sigset_t def, mask;
    sigemptyset(&def);
    for (int sig : {SIGPIPE, SIGCHLD, SIGTERM, SIGINT}) sigaddset(&def, sig);
    sigemptyset(&mask);

    err = posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    if (!err) err = posix_spawnattr_setsigdefault(&attr, &def);
    if (!err) err = posix_spawnattr_setsigmask(&attr, &mask);
    if (!err)
        err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF |
                                                  POSIX_SPAWN_SETSIGMASK);
    if (!err) err = posix_spawnp(pid, args[0], &fa, &attr, args.data(), envp.data());

    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    return err;
}
