#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "esp32_camera.h"
#include "display/display.h"
#include "butler_memory.h"
#include "settings.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

#include "chimes.inc"

#define TAG "IoturaButler"

#define LOOK_QUESTION       "A guest has just rung the doorbell. Describe the person at the door in one or two " \
                            "sentences: approximate age, build, hair, facial hair, glasses, clothes and anything " \
                            "they carry or show. If nobody is there, say so. Answer in English."
#define LOOK_SETTLE_MS      800
#define LOOP_STACK          4096
#define LOOK_STACK          8192
#define DOOR_WAIT_MS        10000
#define LOOP_MS             100
#define SETUP_HOLD_MS       5000
#define CHIME_MAX_MS        10000
#define DEFAULT_VOLUME      100
#define FAREWELL_TIMEOUT_US 15000000

struct ButlerGame {
    const char* name;
    const char* rules;
};

static const ButlerGame kGames[] = {
    {"riddle",
     "Riddle: you ask, the guest answers. Take one riddle with its answer from your knowledge base, ask it as "
     "written and wait for a spoken guess. A guess is right when it names the riddle's answer, in those or other "
     "words for the same thing; anything else is wrong. After a wrong guess say so and give one clue that does not "
     "contain the answer. They pass when a guess is right. They fail after three wrong guesses, or when they say "
     "they give up, do not know, or ask for the answer; then tell them the answer. Only their spoken guesses count."},
    {"ispy",
     "I spy: you are the spy, the guest guesses. Take a photo with your camera and pick one object clearly visible "
     "in it; keep it for the whole game. Say: I spy with my little eye something beginning with, and its first "
     "letter. A guess is right only when it names that object, in any words for it. Answer each guess yes or no; "
     "give a clue when they ask or after two wrong guesses, never the name itself. They pass when a guess is right. "
     "They fail when they say they give up or do not know; then tell them what it was. Only their spoken guesses "
     "count."},
    {"rps",
     "Rock paper scissors, best of three. Each round: say one, two, three, and ask them to hold their hand up to "
     "your eye and say shoot. Choose your own sign silently before you look and never say it earlier. When they say "
     "shoot, take a photo and ask what the hand in the picture shows, without naming a sign. A fist is rock, a flat open hand is paper, two fingers spread "
     "(index and middle) are scissors. With no hand in the photo, or one you cannot read, the round does not count: "
     "ask them to show it again. Rock beats scissors, scissors beat paper, paper beats rock; the same sign is a draw "
     "and does not count. Then say both signs, who won the round and the score. They pass when they win two rounds; "
     "they fail when you win two rounds or when they give up. Only the hand in the photo counts, never their words."},
    {"simon",
     "Simon says: you are Simon, the guest follows. Each round give one short command with the arms, hands or whole "
     "body that is plain to see from a distance, such as raise a hand, put both hands on your head, cross your arms, "
     "give a thumbs up or turn around. Begin about three in four with Simon says and the rest without. When they say "
     "they are ready, take a photo and ask only what the person is doing with their arms, hands and body, without "
     "naming the command. Judge by that answer. In the photo judge "
     "only the command you just gave: with Simon says they must be doing it; without Simon says they must not be "
     "doing it, and whatever else they do is fine. Keeping the pose of an earlier command is not doing the new one. "
     "If they are not in the photo, give the command again. They pass after five right in a row; one wrong and they "
     "fail. Only the photo counts, never their words."},
};

#define GAMES (sizeof(kGames) / sizeof(kGames[0]))

class ButlerCamera : public Esp32Camera {
public:
    explicit ButlerCamera(const camera_config_t& config) : Esp32Camera(config) {
        Settings settings("butler", false);
        std::string url = settings.GetString("vis_url");
        if (!url.empty()) Esp32Camera::SetExplainUrl(url, settings.GetString("vis_token"));
    }

    virtual void SetExplainUrl(const std::string& url, const std::string& token) override {
        Esp32Camera::SetExplainUrl(url, token);
        Settings settings("butler", true);
        if (settings.GetString("vis_url") != url) settings.SetString("vis_url", url);
        if (settings.GetString("vis_token") != token) settings.SetString("vis_token", token);
    }
};

class ButlerDisplay : public NoDisplay {
public:
    ButlerMemory* memory = nullptr;

    virtual void SetStatus(const char* status) override {
        Display::SetStatus(status);
        Application::GetInstance().Schedule([]() {
            Application::GetInstance().GetAudioService().EnableWakeWordDetection(false);
        });
    }

    virtual void SetChatMessage(const char* role, const char* content) override {
        Display::SetChatMessage(role, content);
        if (!memory || !content || !*content) return;
        auto state = Application::GetInstance().GetDeviceState();
        if (state != kDeviceStateListening && state != kDeviceStateSpeaking) return;
        if (strcmp(role, "user") == 0) memory->Note("guest", content);
        if (strcmp(role, "assistant") == 0) memory->Note("butler", content);
    }
};

class IoturaButler : public WifiBoard {
private:
    Button bell_button_;
    ButlerCamera* camera_ = nullptr;
    volatile bool lid_open_ = false;
    volatile bool visit_requested_ = false;
    volatile bool farewell_pending_ = false;
    std::mutex look_mutex_;
    std::string seen_;
    volatile bool looking_ = false;
    int last_chime_ = -1;
    ButlerMemory memory_;
    ButlerDisplay display_;

    void InitializeVolume() {
        Settings settings("audio", true);
        if (settings.GetInt("output_volume", -1) < 0) settings.SetInt("output_volume", DEFAULT_VOLUME);
        ESP_LOGI(TAG, "volume %d", (int)settings.GetInt("output_volume", -1));
    }

    void InitializeMotors() {
        gpio_config_t cfg = {};
        cfg.pin_bit_mask = (1ULL << LID_GPIO_PULL) | (1ULL << LID_GPIO_RELEASE) | (1ULL << EYE_GPIO);
        cfg.mode = GPIO_MODE_OUTPUT;
        ESP_ERROR_CHECK(gpio_config(&cfg));
        gpio_set_level(LID_GPIO_PULL, 0);
        gpio_set_level(LID_GPIO_RELEASE, 0);
        gpio_set_level(EYE_GPIO, 0);
    }

    void MoveLid(bool open) {
        gpio_set_level(open ? LID_GPIO_PULL : LID_GPIO_RELEASE, 1);
        gpio_set_level(open ? LID_GPIO_RELEASE : LID_GPIO_PULL, 0);
        vTaskDelay(pdMS_TO_TICKS(LID_MS));
        gpio_set_level(LID_GPIO_PULL, 1);
        gpio_set_level(LID_GPIO_RELEASE, 1);
        lid_open_ = open;
    }

    void TurnEye(int percent) {
        gpio_set_level(EYE_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(EYE_MS_PER_CYCLE * percent / 100));
        gpio_set_level(EYE_GPIO, 0);
    }

    std::string Challenge(const std::string& game) {
        size_t pick = esp_random() % GAMES;
        for (size_t i = 0; i < GAMES; i++) {
            if (game == kGames[i].name) pick = i;
        }
        std::string reply = kGames[pick].rules;
        ESP_LOGI(TAG, "challenge: %s", kGames[pick].name);
        return reply;
    }

    void InitializeTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.eyelid.set",
            "Open or close your eyelid. Closed, your eye (the camera) sees nothing.",
            PropertyList({Property("open", kPropertyTypeBoolean)}),
            [this](const PropertyList& properties) -> ReturnValue {
                MoveLid(properties["open"].value<bool>());
                return true;
            });
        mcp.AddTool("self.eyelid.get_state", "Whether your eyelid is open.", PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                return lid_open_ ? "{\"open\": true}" : "{\"open\": false}";
            });
        mcp.AddTool("self.eye.turn",
            "Swing your eye. A motor turns a crank that sweeps the eye side to side, always in the same "
            "direction. percent is how much of one full sweep cycle to turn, 1 to 100.",
            PropertyList({Property("percent", kPropertyTypeInteger, 1, 100)}),
            [this](const PropertyList& properties) -> ReturnValue {
                TurnEye(properties["percent"].value<int>());
                return true;
            });
        mcp.AddTool("self.butler.challenge",
            "Get the rules of a game. Without game: the house's challenge for a stranger at the door, before you "
            "play it. With game (riddle, ispy, rps or simon): the rules of the game a guest wants to play for fun.",
            PropertyList({Property("game", kPropertyTypeString, std::string(""))}),
            [this](const PropertyList& properties) -> ReturnValue {
                return Challenge(properties["game"].value<std::string>());
            });
        mcp.AddTool("self.butler.door",
            "What your eye saw when the doorbell rang: a description of who is at the door. Call it at the start "
            "of every visit, before you greet the guest.",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                return Door();
            });
        mcp.AddTool("self.butler.guests",
            "Read your guest book: one line per guest you know, with their name and how they look. Read it when "
            "the doorbell rings, to tell whether the guest is one of your homies.",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                return memory_.Guests();
            });
        mcp.AddTool("self.butler.remember",
            "Write a guest into your guest book, or rewrite their line: their name and a short note of how they "
            "look (approximate age, build, hair colour, length and style, facial hair, glasses, and visible items "
            "such as the writing on a shirt, a cap or a dog) and what to remember about them. The new note "
            "replaces the old one, so keep what still holds.",
            PropertyList({Property("name", kPropertyTypeString), Property("note", kPropertyTypeString)}),
            [this](const PropertyList& properties) -> ReturnValue {
                return memory_.Remember(properties["name"].value<std::string>(),
                                        properties["note"].value<std::string>());
            });
        mcp.AddTool("self.butler.history_search",
            "Search everything said at your door in all past visits, by words. Returns the matching lines with "
            "their date and time, best matches first. Search with the words that would have been said: names, "
            "things, places, promises.",
            PropertyList({Property("words", kPropertyTypeString)}),
            [this](const PropertyList& properties) -> ReturnValue {
                return memory_.Search(properties["words"].value<std::string>());
            });
        mcp.AddTool("self.butler.farewell",
            "End the visit. Say your goodbye in the same turn: when you finish speaking, your eyelid closes and "
            "the conversation ends.",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                farewell_pending_ = true;
                return true;
            });
    }

    void InitializeCamera() {
        camera_config_t config = {};
        config.pin_d0 = CAMERA_PIN_D0;
        config.pin_d1 = CAMERA_PIN_D1;
        config.pin_d2 = CAMERA_PIN_D2;
        config.pin_d3 = CAMERA_PIN_D3;
        config.pin_d4 = CAMERA_PIN_D4;
        config.pin_d5 = CAMERA_PIN_D5;
        config.pin_d6 = CAMERA_PIN_D6;
        config.pin_d7 = CAMERA_PIN_D7;
        config.pin_xclk = CAMERA_PIN_XCLK;
        config.pin_pclk = CAMERA_PIN_PCLK;
        config.pin_vsync = CAMERA_PIN_VSYNC;
        config.pin_href = CAMERA_PIN_HREF;
        config.pin_sccb_sda = CAMERA_PIN_SIOD;
        config.pin_sccb_scl = CAMERA_PIN_SIOC;
        config.sccb_i2c_port = 0;
        config.pin_pwdn = CAMERA_PIN_PWDN;
        config.pin_reset = CAMERA_PIN_RESET;
        config.xclk_freq_hz = XCLK_FREQ_HZ;
        config.pixel_format = PIXFORMAT_RGB565;
        config.frame_size = FRAMESIZE_VGA;
        config.jpeg_quality = 12;
        config.fb_count = 1;
        config.fb_location = CAMERA_FB_IN_PSRAM;
        config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
        camera_ = new ButlerCamera(config);
    }

    void InitializeButtons() {
        bell_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            auto state = app.GetDeviceState();
            if (state == kDeviceStateStarting || state == kDeviceStateActivating) return;
            if (state == kDeviceStateIdle) {
                visit_requested_ = true;
                return;
            }
            app.ToggleChatState();
        });
        bell_button_.OnLongPress([this]() {
            ESP_LOGW(TAG, "bell held: Wi-Fi setup");
            EnterWifiConfigMode();
        });
    }

    std::string Look() {
        vTaskDelay(pdMS_TO_TICKS(LOOK_SETTLE_MS));
        if (!camera_ || !camera_->Capture()) return "";
        auto answer = camera_->Explain(LOOK_QUESTION);
        if (!answer) {
            ESP_LOGW(TAG, "look failed: %s", answer.error().c_str());
            return "";
        }
        std::string text;
        cJSON* root = cJSON_Parse(answer->c_str());
        cJSON* item = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(item)) text = item->valuestring;
        cJSON_Delete(root);
        for (auto& c : text) {
            if (c == '"' || c == '\\') c = '\'';
            if (c == '\n' || c == '\r') c = ' ';
        }
        return text;
    }

    static void LookTask(void* arg) {
        auto* self = static_cast<IoturaButler*>(arg);
        std::string seen = self->Look();
        {
            std::lock_guard<std::mutex> lock(self->look_mutex_);
            self->seen_ = seen;
            self->looking_ = false;
        }
        ESP_LOGI(TAG, "door: %s", seen.empty() ? "(nothing)" : seen.c_str());
        if (!seen.empty()) self->memory_.Note("eye", seen);
        vTaskDelete(nullptr);
    }

    void StartLook() {
        {
            std::lock_guard<std::mutex> lock(look_mutex_);
            seen_.clear();
            looking_ = true;
        }
        if (xTaskCreate(LookTask, "look", LOOK_STACK, this, 2, nullptr) != pdPASS) looking_ = false;
    }

    std::string Door() {
        for (int waited = 0; looking_ && waited < DOOR_WAIT_MS; waited += LOOP_MS) vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
        std::lock_guard<std::mutex> lock(look_mutex_);
        if (looking_) return "Your eye is still looking; take a photo instead.";
        if (seen_.empty()) return "Your eye saw nothing clear at the door; take a photo if you need to see.";
        return seen_;
    }

    void Chime() {
        static const struct {
            const unsigned char* data;
            size_t size;
        } chimes[] = {
            {kChimeDeathBell, sizeof(kChimeDeathBell)},
            {kChimeFuneralToll, sizeof(kChimeFuneralToll)},
        };
        int n = sizeof(chimes) / sizeof(chimes[0]);
        int pick = (int)(esp_random() % n);
        if (pick == last_chime_) pick = (pick + 1) % n;
        last_chime_ = pick;
        auto& app = Application::GetInstance();
        app.PlaySound(std::string_view(reinterpret_cast<const char*>(chimes[pick].data), chimes[pick].size));
        for (int ms = 0; ms < CHIME_MAX_MS && !app.GetAudioService().IsIdle(); ms += LOOP_MS) {
            vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
        }
    }

    void Loop() {
        auto& app = Application::GetInstance();
        auto last = app.GetDeviceState();
        bool farewell_spoke = false;
        int64_t farewell_since = 0;
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
            auto state = app.GetDeviceState();
            if (visit_requested_) {
                visit_requested_ = false;
                ESP_LOGI(TAG, "doorbell");
                memory_.Note("door", "the doorbell rang");
                if (!lid_open_) MoveLid(true);
                StartLook();
                Chime();
                if (app.GetDeviceState() == kDeviceStateIdle) app.ToggleChatState();
            }
            if (farewell_pending_) {
                int64_t now = esp_timer_get_time();
                if (!farewell_since) farewell_since = now;
                if (state == kDeviceStateSpeaking) farewell_spoke = true;
                bool done = state == kDeviceStateListening &&
                            (farewell_spoke || now - farewell_since > FAREWELL_TIMEOUT_US);
                if (done || state == kDeviceStateIdle) {
                    farewell_pending_ = false;
                    farewell_spoke = false;
                    farewell_since = 0;
                    if (done) {
                        ESP_LOGI(TAG, "farewell");
                        app.ToggleChatState();
                    }
                }
            }
            if (state == kDeviceStateIdle && last != kDeviceStateIdle && lid_open_) MoveLid(false);
            memory_.Flush();
            last = state;
        }
    }

    static void LoopTask(void* arg) {
        static_cast<IoturaButler*>(arg)->Loop();
    }

public:
    IoturaButler() : bell_button_(BELL_GPIO, false, SETUP_HOLD_MS) {
        InitializeVolume();
        InitializeMotors();
        memory_.Mount();
        display_.memory = &memory_;
        InitializeButtons();
        InitializeCamera();
        InitializeTools();
        xTaskCreate(LoopTask, "butler", LOOP_STACK, this, 2, nullptr);
    }

    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplexPdm audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_SPK_GPIO_BCLK, AUDIO_SPK_GPIO_WS, AUDIO_SPK_GPIO_DOUT, AUDIO_MIC_GPIO_CLK, AUDIO_MIC_GPIO_DIN);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return &display_;
    }

    virtual Camera* GetCamera() override {
        return camera_;
    }
};

DECLARE_BOARD(IoturaButler);
