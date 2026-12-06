#pragma once

#ifdef _WIN32
#include <conio.h>
#else
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace apexnet {

class ConsoleInput {
public:
    explicit ConsoleInput(bool interactive) : interactive_(interactive) {
#ifndef _WIN32
        if (interactive_ && tcgetattr(STDIN_FILENO, &original_) == 0) {
            auto mode = original_;
            mode.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
            mode.c_cc[VMIN] = 0;
            mode.c_cc[VTIME] = 0;
            restore_ = tcsetattr(STDIN_FILENO, TCSANOW, &mode) == 0;
        }
        interactive_ = restore_;
#endif
    }
    ~ConsoleInput() {
#ifndef _WIN32
        if (restore_)
            tcsetattr(STDIN_FILENO, TCSANOW, &original_);
#endif
    }
    ConsoleInput(const ConsoleInput&) = delete;
    ConsoleInput& operator=(const ConsoleInput&) = delete;

    int next() const {
        if (!interactive_)
            return -1;
#ifdef _WIN32
        return _kbhit() ? _getch() : -1;
#else
        pollfd input{STDIN_FILENO, POLLIN, 0};
        unsigned char ch;
        if (poll(&input, 1, 0) != 1 || !(input.revents & POLLIN) ||
            read(STDIN_FILENO, &ch, 1) != 1)
            return -1;
        return ch == '\n' ? '\r' : ch == 127 ? '\b' : ch;
#endif
    }

private:
    bool interactive_;
#ifndef _WIN32
    termios original_{};
    bool restore_ = false;
#endif
};

} // namespace apexnet
