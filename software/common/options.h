// Reference implementation, not for use on air. See software/README.md.
//
// Just enough command line parsing: --name value, or --flag on its own.
#pragma once
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

class Options {
public:
    Options(int argc, char **argv, const char *help) : argc_(argc), argv_(argv) {
        if (flag("--help") || flag("-h")) {
            puts(help);
            exit(0);
        }
    }
    bool flag(const char *name) const {
        for (int i = 1; i < argc_; i++)
            if (!strcmp(argv_[i], name)) return true;
        return false;
    }
    std::string text(const char *name, const char *fallback) const {
        for (int i = 1; i + 1 < argc_; i++)
            if (!strcmp(argv_[i], name)) return argv_[i + 1];
        return fallback;
    }
    int number(const char *name, int fallback) const { return std::stoi(text(name, std::to_string(fallback).c_str())); }

private:
    int argc_;
    char **argv_;
};

inline std::atomic<bool> running{true};
inline void stopOnCtrlC() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    signal(SIGINT, [](int) { running = false; });
}
