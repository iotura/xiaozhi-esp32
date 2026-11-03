#pragma once

#include <deque>
#include <mutex>
#include <string>

class ButlerMemory {
public:
    bool Mount();
    bool Ready() const { return ready_; }

    void Note(const char* who, const std::string& text);
    void Flush();

    std::string Guests();
    std::string Remember(const std::string& name, const std::string& note);
    std::string Search(const std::string& words);

private:
    bool ready_ = false;
    std::mutex mutex_;
    std::deque<std::string> pending_;
};
