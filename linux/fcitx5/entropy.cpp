// SPDX-License-Identifier: GPL-3.0-or-later
#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>
#include <fcitx-utils/utf8.h>
#include <fcitx/instance.h>
#include <fcitx/surroundingtext.h>
#include <fcitx-utils/standardpaths.h>
#include <fcitx-utils/dbus/bus.h>

#include <chrono>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

// Fcitx5's dbus_public.h exports this function. The Core SDK alone
// suffices to call it without requiring the optional module headers.
FCITX_ADDON_DECLARE_FUNCTION(DBusModule, bus, fcitx::dbus::Bus *());

namespace {
using namespace fcitx;
constexpr auto statusName = "org.ergohaven.Entropy.Fcitx5";
using Clock = std::chrono::steady_clock;

struct Expansion {
    int count = 0;
    int cursor = 0;
    std::string prefix;
    std::string text;
};

// Keep Python and user rule parsing outside the input method process. A
// stalled worker must never hold up typing indefinitely or return a stale
// expansion for the next key.
class Matcher {
    int fd = -1;
    bool ready = false;
    Clock::time_point retry{};

    void stop() {
        if (fd >= 0) {
            close(fd);
            fd = -1;
            // EOF terminates the worker. Fcitx reaps children on SIGCHLD.
            ready = false;
            retry = Clock::now() + std::chrono::seconds(1);
        }
    }

    bool start() {
        if (fd >= 0) return true;
        if (Clock::now() < retry) return false;
        retry = Clock::now() + std::chrono::seconds(1);
        auto script = StandardPaths::global().locate(
            StandardPathsType::Data, "entropy/fcitx5/engine.py");
        if (script.empty()) return false;
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) return false;
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, pair[1], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&actions, pair[1], STDOUT_FILENO);
        std::string path = script.string();
        std::string executable = "python3";
        std::string isolated = "-I";
        std::string mode = "--fcitx5";
        char *args[] = {executable.data(), isolated.data(), path.data(), mode.data(), nullptr};
        pid_t pid;
        int error = posix_spawnp(&pid, args[0], &actions, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&actions);
        close(pair[1]);
        if (error) {
            close(pair[0]);
            return false;
        }
        fd = pair[0];
        return true;
    }

    bool readBytes(char *data, size_t size, Clock::time_point deadline) {
        while (size) {
            auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            pollfd ready{fd, POLLIN, 0};
            if (remaining.count() <= 0 || poll(&ready, 1, remaining.count()) <= 0) return false;
            auto n = recv(fd, data, size, MSG_DONTWAIT);
            if (n <= 0) return false;
            data += n;
            size -= n;
        }
        return true;
    }

    bool exchange(const std::string &key, Expansion &result) {
        auto deadline = Clock::now() + std::chrono::milliseconds(30);
        auto request = key + "\n";
        if (send(fd, request.data(), request.size(), MSG_NOSIGNAL | MSG_DONTWAIT)
            != static_cast<ssize_t>(request.size())) return false;
        std::string header;
        char ch;
        do {
            if (header.size() >= 64 || !readBytes(&ch, 1, deadline)) return false;
            header += ch;
        } while (ch != '\n');
        size_t prefixSize, size;
        std::istringstream fields(header);
        if (!(fields >> result.count >> result.cursor >> prefixSize >> size) ||
            prefixSize > 512 ||
            result.count < 0 || result.count > 128 || result.cursor < 0 ||
            size > 1024 * 1024 || static_cast<size_t>(result.cursor) > size) return false;
        result.prefix.resize(prefixSize);
        if (!readBytes(result.prefix.data(), prefixSize, deadline)) return false;
        result.text.resize(size);
        return readBytes(result.text.data(), size, deadline);
    }

public:
    Matcher() { start(); }
    ~Matcher() { stop(); }

    Expansion process(const std::string &key) {
        Expansion result;
        if (!start()) return {};
        if (!ready) {
            // Python startup can take longer than the per-key deadline.
            // Pass keys through until the worker has finished importing.
            char message;
            auto n = recv(fd, &message, 1, MSG_DONTWAIT);
            if (n < 0 && errno == EAGAIN) return {};
            if (n != 1 || message != 'R') {
                stop();
                return {};
            }
            ready = true;
        }
        if (exchange(key, result)) return result;
        stop();
        return {};
    }
};

class Entropy final : public AddonInstance {
    Instance *instance;
    dbus::Bus *statusBus = nullptr;
    Matcher matcher;
    std::vector<std::unique_ptr<HandlerTableEntry<EventHandler>>> handlers;
    InputContext *current = nullptr;

    void reset() {
        if (current) matcher.process("reset");
        current = nullptr;
    }

    static void tap(InputContext *ic, KeySym sym) {
        ic->forwardKey(Key(sym));
        ic->forwardKey(Key(sym), true);
    }

    void keyEvent(KeyEvent &event) {
        if (event.isRelease()) return;
        auto *ic = event.inputContext();
        auto key = event.rawKey();
        auto flags = ic->capabilityFlags();
        const auto &surrounding = ic->surroundingText();
        if (current != ic) reset();
        if (flags.testAny(CapabilityFlag::PasswordOrSensitive) ||
            (surrounding.isValid() && surrounding.cursor() != surrounding.anchor()) ||
            !ic->inputPanel().preedit().empty() || !ic->inputPanel().clientPreedit().empty() ||
            !instance->inputMethod(ic).starts_with("keyboard-") ||
            key.states().testAny(KeyStates(KeyState::Ctrl) | KeyState::Alt | KeyState::Super |
                                 KeyState::Super2 | KeyState::Meta | KeyState::Hyper)) {
            reset();
            return;
        }
        if (key.isModifier()) return;
        current = ic;
        if (key.sym() == FcitxKey_BackSpace) {
            matcher.process("backspace");
            return;
        }
        if (Key::keySymToUnicode(key.sym()) < 32) {
            reset();
            return;
        }
        auto match = matcher.process(Key::keySymToUTF8(key.sym()));
        if (!match.count) return;
        int previous = match.count - 1;
        bool canDelete = flags.test(CapabilityFlag::SurroundingText) && surrounding.isValid();
        // WezTerm on Wayland reports a valid but empty surrounding string
        // and omits the terminal capability. Its line editor handles DEL.
        const bool terminal = flags.test(CapabilityFlag::Terminal) ||
            (surrounding.text().empty() && (ic->program() == "org.wezfurlong.wezterm" ||
                                            ic->program() == "wezterm"));
        if (canDelete && !terminal) {
            // A mouse click or an edit by the application may have moved
            // the cursor since the trigger was typed.
            const auto &text = surrounding.text();
            if (surrounding.cursor() < static_cast<unsigned>(previous)) return;
            auto bytes = utf8::ncharByteLength(text.begin(), surrounding.cursor());
            if (!std::string_view(text).substr(0, bytes).ends_with(match.prefix)) return;
        }
        event.filterAndAccept();
        if (terminal) {
            match.text.insert(0, previous, '\x7f');
        } else if (previous && canDelete) {
            ic->deleteSurroundingText(-previous, previous);
        } else {
            for (int i = 0; i < previous; ++i) tap(ic, FcitxKey_BackSpace);
        }
        ic->commitString(match.text);
        for (int i = 0; i < match.cursor; ++i) tap(ic, FcitxKey_Left);
    }

public:
    explicit Entropy(Instance *instance) : instance(instance) {
        // GetAddons only reports configuration. This name lives exactly
        // as long as the loaded addon and exposes no input or rule data.
        if (auto *module = instance->addonManager().addon("dbus")) {
            auto *bus = module->call<IDBusModule::bus>();
            if (bus && bus->requestName(statusName, dbus::RequestNameFlag::None)) {
                statusBus = bus;
            }
        }
        handlers.push_back(instance->watchEvent(
            EventType::InputContextKeyEvent, EventWatcherPhase::PreInputMethod,
            [this](Event &event) { keyEvent(static_cast<KeyEvent &>(event)); }));
        for (auto type : {EventType::InputContextFocusIn, EventType::InputContextFocusOut,
                          EventType::InputContextReset, EventType::InputContextDestroyed,
                          EventType::InputContextSwitchInputMethod,
                          EventType::InputContextCapabilityChanged}) {
            handlers.push_back(instance->watchEvent(type, EventWatcherPhase::Default,
                [this](Event &) { reset(); }));
        }
    }

    ~Entropy() override {
        if (statusBus) statusBus->releaseName(statusName);
    }
};

class EntropyFactory final : public AddonFactory {
    AddonInstance *create(AddonManager *manager) override {
        return new Entropy(manager->instance());
    }
};
}

FCITX_ADDON_FACTORY(EntropyFactory)
