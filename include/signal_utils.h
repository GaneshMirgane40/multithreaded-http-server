#ifndef SIGNAL_UTILS_H
#define SIGNAL_UTILS_H

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>

// Async-signal-safe shutdown coordinator using volatile sig_atomic_t flags
// and a non-blocking POSIX self-pipe. Shared by both http_server and
// load_balancer so signal handlers never invoke C++ objects, iostreams,
// mutexes, close(), or shutdown().
class SignalController
{
private:
    int pipeFds[2];
    bool installed;

    static inline volatile sig_atomic_t g_shutdownRequested = 0;
    static inline volatile sig_atomic_t g_lastSignal = 0;
    static inline volatile sig_atomic_t g_wakeWriteFd = -1;

    static void signalHandler(int signum)
    {
        int savedErrno = errno;
        g_lastSignal = signum;
        g_shutdownRequested = 1;

        int writeFd = static_cast<int>(g_wakeWriteFd);
        if(writeFd >= 0)
        {
            const char byte = 1;
            ssize_t ignored = ::write(writeFd, &byte, 1);
            (void)ignored;
        }

        errno = savedErrno;
    }

    static bool configurePipeFd(int fd)
    {
        int flags = ::fcntl(fd, F_GETFL, 0);
        if(flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        {
            return false;
        }

        int fdFlags = ::fcntl(fd, F_GETFD, 0);
        if(fdFlags < 0 || ::fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC) < 0)
        {
            return false;
        }

        return true;
    }

public:
    SignalController()
        : pipeFds{-1, -1},
          installed(false)
    {
    }

    ~SignalController()
    {
        restore();
    }

    SignalController(const SignalController&) = delete;
    SignalController& operator=(const SignalController&) = delete;

    bool install()
    {
        if(installed)
        {
            return true;
        }

        std::signal(SIGPIPE, SIG_IGN);

        if(::pipe(pipeFds) < 0)
        {
            return false;
        }

        if(!configurePipeFd(pipeFds[0]) || !configurePipeFd(pipeFds[1]))
        {
            ::close(pipeFds[0]);
            ::close(pipeFds[1]);
            pipeFds[0] = -1;
            pipeFds[1] = -1;
            return false;
        }

        g_shutdownRequested = 0;
        g_lastSignal = 0;
        g_wakeWriteFd = pipeFds[1];

        struct sigaction sa{};
        sa.sa_handler = signalHandler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;

        if(::sigaction(SIGINT, &sa, nullptr) < 0
           || ::sigaction(SIGTERM, &sa, nullptr) < 0)
        {
            restore();
            return false;
        }

        installed = true;
        return true;
    }

    void restore()
    {
        if(installed)
        {
            std::signal(SIGINT, SIG_DFL);
            std::signal(SIGTERM, SIG_DFL);
            installed = false;
        }

        g_wakeWriteFd = -1;

        if(pipeFds[0] >= 0)
        {
            ::close(pipeFds[0]);
            pipeFds[0] = -1;
        }
        if(pipeFds[1] >= 0)
        {
            ::close(pipeFds[1]);
            pipeFds[1] = -1;
        }
    }

    int wakeFd() const
    {
        return pipeFds[0];
    }

    static bool isShutdownRequested()
    {
        return g_shutdownRequested != 0;
    }

    static int lastSignal()
    {
        return static_cast<int>(g_lastSignal);
    }

    static const char* signalName(int signum)
    {
        if(signum == SIGINT) return "SIGINT";
        if(signum == SIGTERM) return "SIGTERM";
        if(signum == 0) return "none";
        return "signal";
    }
};

#endif
