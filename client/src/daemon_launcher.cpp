#include <daemon_utils/daemon_launcher.h>

#include <cstdio>
#include <FileUtil.h>
#include <log.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <chrono>
#include <thread>
#include <stdexcept>
#else
#include <unistd.h>
#include <sys/stat.h>
#endif

#if defined(_WIN32)
#elif defined(__APPLE__) || defined(__FreeBSD__)
#include <chrono>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <time.h>
#include <fcntl.h>
#else
#include <sys/inotify.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <simpleipc/common/io_handler.h>
#include <future>
#endif

using namespace daemon_utils;

#ifdef _WIN32

static std::string quote_argument(std::string const& a) {
    if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos)
        return a;
    std::string r = "\"";
    size_t backslashes = 0;
    for (char c : a) {
        if (c == '\\') {
            backslashes++;
            continue;
        }
        if (c == '"') {
            r.append(backslashes * 2 + 1, '\\');
            r += '"';
        } else {
            r.append(backslashes, '\\');
            r += c;
        }
        backslashes = 0;
    }
    r.append(backslashes * 2, '\\');
    r += '"';
    return r;
}

static bool path_exists(std::string const& path) {
    return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

pid_t daemon_launcher::start() {
    std::string cwd = get_cwd();
    std::vector<std::string> args = get_arguments();
    if (args.empty())
        throw std::runtime_error("no daemon arguments");
    std::string cmd;
    for (auto const& a : args) {
        if (!cmd.empty())
            cmd += ' ';
        cmd += quote_argument(a);
    }
    STARTUPINFOA si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    DWORD attrs = GetFileAttributesA(cwd.c_str());
    bool cwd_ok = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
    Log::trace("DaemonLauncher", "Starting daemon: %s", args[0].c_str());
    if (!CreateProcessA(nullptr, &cmd[0], nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW, nullptr,
                        cwd_ok ? cwd.c_str() : nullptr, &si, &pi)) {
        Log::error("DaemonLauncher", "CreateProcess error %lu", (unsigned long) GetLastError());
        throw std::runtime_error("CreateProcess failed");
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (pid_t) pi.dwProcessId;
}

void daemon_launcher::open(simpleipc::client::service_client_impl& impl) {
    if (path_exists(service_path)) {
        try {
            impl.open(service_path);
            return;
        } catch (std::exception& e) {
            Log::info("DaemonLauncher", "Daemon file exists, but we could not open it (%s); "
                    "starting the service anyways", e.what());
        }
    }

    FileUtil::mkdirRecursive(FileUtil::getParent(service_path));
    pid_t proc = start();
    HANDLE ph = OpenProcess(SYNCHRONIZE, FALSE, (DWORD) proc);

    auto wait_until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < wait_until) {
        if (path_exists(service_path))
            break;
        if (ph != nullptr && WaitForSingleObject(ph, 0) == WAIT_OBJECT_0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (ph != nullptr)
        CloseHandle(ph);

    impl.open(service_path);
}

#else

pid_t daemon_launcher::start() {
    std::string cwd = get_cwd();
    std::vector<std::string> args = get_arguments();
    pid_t ret;
    if (!(ret = fork())) {
        setsid();
        chdir(cwd.c_str());
        char** argv = (char**) alloca(sizeof(char*) * (args.size() + 1));
        for (int i = 0; i < args.size(); i++)
            argv[i] = &args[i][0];
        argv[args.size()] = nullptr;
        Log::trace("DaemonLauncher", "Starting daemon: %s", argv[0]);
        int r = execv(argv[0], argv);
        Log::error("DaemonLauncher", "execv error %i", r);
        _exit(1);
    }
    if (ret < 0)
        throw std::runtime_error("fork failed");
    return ret;
}

void daemon_launcher::open(simpleipc::client::service_client_impl& impl) {
    struct stat s;
    if (!stat(service_path.c_str(), &s) && S_ISSOCK(s.st_mode)) {
        // try open
        try {
            impl.open(service_path);
            return;
        } catch (std::exception& e) {
            // open failed
            Log::info("DaemonLauncher", "Daemon file exists, but we could not open it (%s); "
                    "starting the service anyways", e.what());
        }
    }

#if defined(__APPLE__) || defined(__FreeBSD__)
    remove(service_path.c_str());

    int kq = kqueue();
    std::string dir = FileUtil::getParent(service_path);
    FileUtil::mkdirRecursive(dir);
    int f = ::open(dir.c_str(), O_RDONLY);

    pid_t proc = start();

    struct kevent k_ev[2];
    EV_SET(&k_ev[0], f, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, NULL);
    EV_SET(&k_ev[1], proc, EVFILT_PROC, EV_ADD | EV_CLEAR, NOTE_EXIT, 0, NULL);
    kevent(kq, k_ev, 2, NULL, 0, NULL);

    struct kevent ev_set;
    struct kevent ev_list[2];
    int n;

    auto wait_until = std::chrono::system_clock::now() + std::chrono::seconds(10);

    // If the process dies or a file is created, open
    while(true) {
        long long remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                wait_until - std::chrono::system_clock::now()).count();
        if (remaining <= 50) // exit the loop anyways if we're only 50ms from reaching the end time
            break;

        struct timespec timeout;
        timeout.tv_sec = (int) remaining / 1000;
        timeout.tv_nsec =  (int) (remaining % 1000) * 1000;
        n = kevent(kq, NULL, 0, ev_list, 2, &timeout);
        bool should_exit = false;
        for(int i = 0; i < n; i++) {
            if (ev_list[i].fflags & NOTE_EXIT) { // Process exited
                should_exit = true;
                break;
            }
            if (ev_list[i].fflags & NOTE_WRITE) { // Change happened in the directory
                if (access(service_path.c_str(), F_OK) == 0) {
                    should_exit = true;
                    break;
                }
            }
        }
        if (should_exit)
            break;
    }

    close(f);
    close(kq);
#else
    // Start the service and wait for the service file to show up
    int fd = inotify_init();
    if (fd < 0)
        throw std::runtime_error("inotify_init failed");
    std::string dir = FileUtil::getParent(service_path);
    FileUtil::mkdirRecursive(dir);
    int wd = inotify_add_watch(fd, dir.c_str(), IN_CREATE);
    if (wd < 0)
        throw std::runtime_error("inotify_add_watch failed");
    std::string service_filename;
    {
        auto iof = service_path.rfind('/');
        if (iof != std::string::npos)
            service_filename = service_path.substr(iof + 1);
        else
            service_filename = service_path;
    }

    // Try to open the file again, in case the service was stated in the meanwhile
    if (!stat(service_path.c_str(), &s) && S_ISSOCK(s.st_mode)) {
        try {
            impl.open(service_path);
            close(fd);
            return;
        } catch (std::exception& e) {
        }
    }

    pid_t proc = start();

    std::promise<void> stop_promise;
    auto stop_future = stop_promise.get_future();

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    int sfd = signalfd(-1, &mask, SFD_NONBLOCK);
    simpleipc::io_handler::get_instance().add_socket(sfd, [proc, &stop_promise](int fd) {
        int status;
        if (waitpid(proc, &status, WNOHANG) == -1)
            return;
        stop_promise.set_value();
    }, [&stop_promise](int fd) {
        stop_promise.set_value();
    });
    simpleipc::io_handler::get_instance().add_socket(fd, [wd, &stop_promise, service_filename](int fd) {
        unsigned int av;
        ioctl(fd, FIONREAD, &av);
        bool bufs = av < 1024 * 16;
        char* buf = (char*) (bufs ? alloca(av) : malloc(av));
        int n = read(fd, buf, av);
        if (n != av) {
            Log::warn("DaemonLauncher", "Didn't read exactly the event size");
            if (!bufs)
                free(buf);
            return;
        }
        size_t o = 0;
        while (o < av) {
            inotify_event& event = *((inotify_event*) &buf[o]);
            if (event.wd == wd) {
                if (strncmp(event.name, service_filename.c_str(), event.len) == 0)
                    stop_promise.set_value();
            }
            o += sizeof(inotify_event) + event.len;
        }
        if (!bufs)
            free(buf);
    }, [&stop_promise](int fd) {
        stop_promise.set_value();
    });

    stop_future.wait_for(std::chrono::seconds(10));
    simpleipc::io_handler::get_instance().remove_socket(sfd);
    simpleipc::io_handler::get_instance().remove_socket(fd);
    close(sfd);
    close(fd);
#endif

    impl.open(service_path);
}
#endif
