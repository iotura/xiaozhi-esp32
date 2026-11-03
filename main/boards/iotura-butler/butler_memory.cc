#include "butler_memory.h"

#include <driver/sdmmc_host.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <vector>

#define TAG "ButlerMemory"

#define MOUNT_POINT  "/sdcard"
#define MEMORY_DIR   MOUNT_POINT "/xiaozhi"
#define VISITS_PATH  MEMORY_DIR "/visits.txt"
#define GUESTS_PATH  MEMORY_DIR "/guests.txt"
#define GUESTS_TMP   MEMORY_DIR "/guests.tmp"
#define MAX_HITS     8
#define MAX_REPLY    3000

static std::string OneLine(const std::string& text) {
    std::string out = text;
    std::replace(out.begin(), out.end(), '\n', ' ');
    std::replace(out.begin(), out.end(), '\r', ' ');
    return out;
}

static std::string Lower(const std::string& text) {
    std::string out = text;
    for (auto& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

static std::string Trim(const std::string& text) {
    size_t a = text.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    size_t b = text.find_last_not_of(" \t");
    return text.substr(a, b - a + 1);
}

static std::string Stamp() {
    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char buf[24];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm_now);
    return buf;
}

static bool ReadLine(FILE* f, std::string& line) {
    line.clear();
    int c;
    while ((c = fgetc(f)) != EOF) {
        if (c == '\n') return true;
        line.push_back((char)c);
    }
    return !line.empty();
}

bool ButlerMemory::Mount() {
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.flags = SDMMC_HOST_FLAG_1BIT;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = GPIO_NUM_7;
    slot.cmd = GPIO_NUM_9;
    slot.d0 = GPIO_NUM_8;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed = false;
    mount_config.max_files = 4;
    sdmmc_card_t* card = nullptr;
    esp_err_t err = esp_vfs_fat_sdmmc_mount(MOUNT_POINT, &host, &slot, &mount_config, &card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no memory card: %s", esp_err_to_name(err));
        return false;
    }
    mkdir(MEMORY_DIR, 0775);
    struct stat st;
    ready_ = stat(MEMORY_DIR, &st) == 0;
    ESP_LOGI(TAG, "memory card %s", ready_ ? "ready" : "unusable");
    return ready_;
}

void ButlerMemory::Note(const char* who, const std::string& text) {
    std::string line = Trim(OneLine(text));
    if (!ready_ || line.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.push_back(Stamp() + " " + who + ": " + line);
}

void ButlerMemory::Flush() {
    std::deque<std::string> lines;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lines.swap(pending_);
    }
    if (lines.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    FILE* f = fopen(VISITS_PATH, "a");
    if (!f) {
        ESP_LOGW(TAG, "cannot append visits");
        return;
    }
    for (auto& line : lines) fprintf(f, "%s\n", line.c_str());
    fclose(f);
}

std::string ButlerMemory::Guests() {
    if (!ready_) return "Your memory card is missing, so you remember no one.";
    std::lock_guard<std::mutex> lock(mutex_);
    FILE* f = fopen(GUESTS_PATH, "r");
    if (!f) return "Your guest book is empty.";
    std::string all, line;
    while (ReadLine(f, line)) {
        if (!line.empty()) all += line + "\n";
    }
    fclose(f);
    return all.empty() ? "Your guest book is empty." : all;
}

std::string ButlerMemory::Remember(const std::string& name, const std::string& note) {
    if (!ready_) return "Your memory card is missing; nothing was written.";
    std::string who = Trim(OneLine(name));
    std::string what = Trim(OneLine(note));
    if (who.empty()) return "A guest needs a name.";
    std::string key = Lower(who) + ":";
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> lines;
    bool known = false;
    FILE* f = fopen(GUESTS_PATH, "r");
    if (f) {
        std::string line;
        while (ReadLine(f, line)) {
            if (line.empty()) continue;
            if (Lower(line).rfind(key, 0) == 0) {
                known = true;
            } else {
                lines.push_back(line);
            }
        }
        fclose(f);
    }
    lines.push_back(who + ": " + what);
    FILE* out = fopen(GUESTS_TMP, "w");
    if (!out) return "The guest book could not be written.";
    for (auto& line : lines) fprintf(out, "%s\n", line.c_str());
    fclose(out);
    remove(GUESTS_PATH);
    if (rename(GUESTS_TMP, GUESTS_PATH) != 0) return "The guest book could not be written.";
    ESP_LOGI(TAG, "%s %s", known ? "rewrote" : "added", who.c_str());
    return known ? "Rewritten." : "Written.";
}

std::string ButlerMemory::Search(const std::string& words) {
    if (!ready_) return "Your memory card is missing, so you remember nothing.";
    std::vector<std::string> terms;
    std::string term;
    for (char c : Lower(words) + " ") {
        if (std::isalnum((unsigned char)c) || (unsigned char)c >= 0x80) {
            term.push_back(c);
        } else {
            if (term.size() >= 2) terms.push_back(term);
            term.clear();
        }
    }
    if (terms.empty()) return "Give at least one word to search for.";
    struct Hit {
        int score;
        long order;
        std::string line;
    };
    std::vector<Hit> hits;
    std::lock_guard<std::mutex> lock(mutex_);
    FILE* f = fopen(VISITS_PATH, "r");
    if (!f) return "Nothing has been said at your door yet.";
    std::string line;
    long order = 0;
    while (ReadLine(f, line)) {
        order++;
        std::string low = Lower(line);
        int score = 0;
        for (auto& t : terms) score += low.find(t) != std::string::npos;
        if (!score) continue;
        hits.push_back({score, order, line});
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
            return a.score != b.score ? a.score > b.score : a.order > b.order;
        });
        if (hits.size() > MAX_HITS) hits.pop_back();
    }
    fclose(f);
    if (hits.empty()) return "No past visit mentions that.";
    std::string reply;
    for (auto& h : hits) {
        if (reply.size() + h.line.size() > MAX_REPLY) break;
        reply += h.line + "\n";
    }
    ESP_LOGI(TAG, "search: %u hit(s)", (unsigned)hits.size());
    return reply;
}
