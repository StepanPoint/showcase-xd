#include <Geode/Geode.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Windows.h>
#include <fstream>
#include <thread>

using namespace geode::prelude;
namespace fs = std::filesystem;

template <class T>
static T opt(char const* key) { return Mod::get()->getSettingValue<T>(key); }
static int num(char const* key) { return static_cast<int>(opt<int64_t>(key)); }
static float real(char const* key) { return static_cast<float>(opt<double>(key)); }

static void notify(std::string const& text, NotificationIcon icon) {
    Notification::create(text, icon, 3.f)->show();
}

// Geode returns asp::fs::Path (UTF-8), the mod works with std::filesystem.
static fs::path toStd(asp::fs::Path const& path) {
    return fs::path(utils::string::utf8ToWide(path.string()));
}
static fs::path saveDir() { return toStd(Mod::get()->getSaveDir()); }

// ---------------------------------------------------------------- ffmpeg

static std::wstring ffmpegExe() {
    fs::path local = toStd(Mod::get()->getConfigDir()) / "ffmpeg.exe";
    std::error_code ec;
    return fs::exists(local, ec) ? local.wstring() : L"ffmpeg.exe";
}

static std::wstring quote(std::wstring const& s) { return L"\"" + s + L"\""; }

// Starts ffmpeg. If input != nullptr, it receives the write end of stdin.
static HANDLE launch(std::wstring cmd, fs::path const& logFile, HANDLE* input) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (input) {
        if (!CreatePipe(&readEnd, &writeEnd, &sa, 1 << 24)) return nullptr;
        SetHandleInformation(writeEnd, HANDLE_FLAG_INHERIT, 0);
    }
    HANDLE log = CreateFileW(logFile.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ,
        &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = readEnd;
    si.hStdOutput = log;
    si.hStdError = log;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);

    if (readEnd) CloseHandle(readEnd);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) {
        if (writeEnd) CloseHandle(writeEnd);
        return nullptr;
    }
    CloseHandle(pi.hThread);
    if (input) *input = writeEnd;
    return pi.hProcess;
}

static bool waitOk(HANDLE process) {
    WaitForSingleObject(process, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process, &code);
    CloseHandle(process);
    return code == 0;
}

static std::string filters(int w, int h, int fps, int samples) {
    std::string f = "[0:v]vflip";
    if (samples > 1) f += fmt::format(",tmix=frames={},fps={}", samples, fps);
    f += fmt::format(
        ",scale={0}:{1}:force_original_aspect_ratio=decrease:flags=lanczos"
        ",pad={0}:{1}:(ow-iw)/2:(oh-ih)/2,format=gbrp", w, h);
    if (opt<bool>("glow")) {
        f += fmt::format(
            ",split[main][hi];[hi]curves=all='0/0 {:.2f}/0 1/1',gblur=sigma={:.1f}[bloom];"
            "[main][bloom]blend=all_mode=screen:all_opacity={:.2f}",
            real("glow-threshold"), real("glow-radius") * h / 1080.f, real("glow-strength"));
    }
    if (int c = num("chromatic")) f += fmt::format(",rgbashift=rh={}:bh={}", -c, c);
    f += fmt::format(",eq=saturation={:.2f}:contrast={:.2f}", real("saturation"), real("contrast"));
    if (real("sharpen") > 0.f) f += fmt::format(",unsharp=5:5:{:.2f}", real("sharpen"));
    if (opt<bool>("vignette")) f += ",vignette=PI/5";
    f += ",format=yuv420p[out]";
    return f;
}

static std::string codecArgs() {
    auto enc = opt<std::string>("encoder");
    int q = num("quality");
    if (enc == "libx264") return fmt::format("-c:v libx264 -crf {} -preset {}", q, opt<std::string>("preset"));
    if (enc == "h264_amf") return fmt::format("-c:v h264_amf -rc cqp -qp_i {0} -qp_p {0}", q);
    if (enc == "h264_qsv") return fmt::format("-c:v h264_qsv -global_quality {}", std::max(q, 1));
    return fmt::format("-c:v {} -rc vbr -cq {} -b:v 0", enc, q);
}

// ---------------------------------------------------------------- recorder

struct Recorder {
    bool pending = false;   // start on the next gameplay frame
    bool active = false;
    bool completed = false;
    bool cheated = false;   // noclip saved the player in this attempt
    HANDLE process = nullptr;
    HANDLE pipe = nullptr;
    int width = 0, height = 0, fps = 60, samples = 1;
    int frames = 0, musicFrame = -1, tailLeft = 0;
    float songOffset = 0.f;
    fs::path video, output, song, logFile;
    std::vector<uint8_t> buffer;

    void start(PlayLayer* pl, int w, int h) {
        pending = false;
        width = w;
        height = h;
        fps = num("fps");
        samples = num("motion-blur");
        frames = 0;
        musicFrame = -1;
        completed = false;

        fs::path dir = saveDir() / "videos";
        std::error_code ec;
        fs::create_directories(dir, ec);
        auto name = fmt::format("level_{}_{}", pl->m_level->m_levelID.value(), std::time(nullptr));
        video = dir / (name + ".video.mp4");
        output = dir / (name + ".mp4");
        logFile = dir / "ffmpeg.log";

        song.clear();
        if (opt<bool>("music")) {
            auto level = pl->m_level;
            std::string raw = level->m_songID > 0
                ? std::string(MusicDownloadManager::sharedState()->pathForSong(level->m_songID))
                : std::string(LevelTools::getAudioFileName(level->m_audioTrack));
            std::string full = CCFileUtils::get()->fullPathForFilename(raw.c_str(), false);
            fs::path p(utils::string::utf8ToWide(full));
            if (fs::exists(p, ec)) song = p;
        }
        songOffset = pl->m_levelSettings->m_songOffset;

        auto res = opt<std::string>("resolution");
        int outH = res == "720p" ? 720 : res == "1440p" ? 1440 : res == "2160p" ? 2160 : 1080;
        int outW = outH * 16 / 9;

        auto args = fmt::format(
            " -y -loglevel error -f rawvideo -pixel_format rgba -video_size {}x{} -framerate {} -i -"
            " -filter_complex \"{}\" -map \"[out]\" {} -r {} ",
            w, h, fps * samples, filters(outW, outH, fps, samples), codecArgs(), fps);
        auto cmd = quote(ffmpegExe()) + utils::string::utf8ToWide(args) + quote(video.wstring());

        process = launch(cmd, logFile, &pipe);
        if (!process) {
            notify("ffmpeg.exe not found", NotificationIcon::Error);
            return;
        }
        buffer.resize(static_cast<size_t>(w) * h * 4);
        active = true;
    }

    void frame(PlayLayer* pl) {
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, buffer.data());

        size_t done = 0;
        while (done < buffer.size()) {
            DWORD written = 0;
            if (!WriteFile(pipe, buffer.data() + done, static_cast<DWORD>(buffer.size() - done), &written, nullptr)) {
                abort();
                notify("ffmpeg error, see videos/ffmpeg.log", NotificationIcon::Error);
                return;
            }
            done += written;
        }
        if (musicFrame < 0 && pl->m_gameState.m_levelTime > 0) musicFrame = frames;
        ++frames;
        if (completed && --tailLeft <= 0) finish();
    }

    // Stops and deletes the unfinished video.
    void abort() {
        if (!active) return;
        active = false;
        CloseHandle(pipe);
        TerminateProcess(process, 1);
        waitOk(process);
        std::error_code ec;
        fs::remove(video, ec);
    }

    // Encoding tail and muxing happen in the background.
    void finish() {
        if (!active) return;
        active = false;
        CloseHandle(pipe);

        int delayMs = static_cast<int>(std::max(musicFrame, 0) * 1000.0 / (fps * samples));
        std::thread([proc = process, video = video, output = output, song = song, log = logFile,
                     delayMs, offset = std::max(songOffset, 0.f), exe = ffmpegExe()] {
            bool ok = waitOk(proc);
            std::error_code ec;
            bool muxed = false;
            if (ok && !song.empty()) {
                auto cmd = quote(exe) + L" -y -loglevel error -i " + quote(video.wstring())
                    + utils::string::utf8ToWide(fmt::format(" -ss {:.3f} -i ", offset))
                    + quote(song.wstring())
                    + utils::string::utf8ToWide(fmt::format(
                        " -map 0:v -map 1:a -af adelay={}:all=1,apad -c:v copy -c:a aac -b:a 320k -shortest ", delayMs))
                    + quote(output.wstring());
                auto p = launch(cmd, log, nullptr);
                muxed = p && waitOk(p);
            }
            if (muxed) fs::remove(video, ec);
            else if (ok) fs::rename(video, output, ec);
            queueInMainThread([ok] {
                notify(ok ? "Showcase saved" : "Render failed, see videos/ffmpeg.log",
                    ok ? NotificationIcon::Success : NotificationIcon::Error);
            });
        }).detach();
    }
};

static Recorder g_rec;

// ---------------------------------------------------------------- macro

struct Input { unsigned step; int down, button, p1; };

struct Macro {
    std::vector<Input> inputs;
    size_t next = 0;
    bool injecting = false;

    static fs::path file(GJGameLevel* level) {
        fs::path dir = saveDir() / "macros";
        std::error_code ec;
        fs::create_directories(dir, ec);
        int id = level->m_levelID.value();
        auto name = id > 0 ? fmt::format("{}.txt", id)
            : fmt::format("local_{}.txt", std::hash<std::string>{}(std::string(level->m_levelName)));
        return dir / name;
    }
    void load(GJGameLevel* level) {
        inputs.clear();
        std::ifstream in(file(level));
        for (Input i; in >> i.step >> i.down >> i.button >> i.p1;) inputs.push_back(i);
    }
    void save(GJGameLevel* level) {
        std::ofstream out(file(level));
        for (auto& i : inputs) out << i.step << ' ' << i.down << ' ' << i.button << ' ' << i.p1 << '\n';
    }
};

static Macro g_macro;

static bool playingMacro() {
    return PlayLayer::get() && opt<std::string>("macro") == "play" && !g_macro.inputs.empty();
}

// ---------------------------------------------------------------- hooks

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        auto pl = PlayLayer::get();
        if (pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            if (playingMacro() && !g_macro.injecting) return;
            if (opt<std::string>("macro") == "record" && !pl->m_isPracticeMode) {
                g_macro.inputs.push_back({m_gameState.m_currentProgress, down, button, isPlayer1});
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto pl = PlayLayer::get();
        if (pl && static_cast<GJBaseGameLayer*>(pl) == this && playingMacro()) {
            g_macro.injecting = true;
            while (g_macro.next < g_macro.inputs.size()
                   && g_macro.inputs[g_macro.next].step <= m_gameState.m_currentProgress) {
                auto& i = g_macro.inputs[g_macro.next++];
                this->handleButton(i.down, i.button, i.p1);
            }
            g_macro.injecting = false;
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

class $modify(PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        g_rec.abort();
        g_rec.cheated = false;
        g_macro.inputs.clear();
        g_macro.next = 0;
        if (opt<std::string>("macro") == "play") g_macro.load(level);
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        g_rec.completed = false;
        g_rec.pending = opt<bool>("enabled");
        return true;
    }

    void resetLevel() {
        // a finished run is saved, a failed one is thrown away
        if (g_rec.completed) g_rec.finish();
        else g_rec.abort();
        g_macro.next = 0;
        if (opt<std::string>("macro") == "record") g_macro.inputs.clear();
        g_rec.cheated = false;
        PlayLayer::resetLevel();
        g_rec.completed = false;
        g_rec.pending = opt<bool>("enabled") && !m_isPracticeMode;
    }

    void togglePracticeMode(bool practice) {
        if (practice) {
            g_rec.abort();
            g_rec.pending = false;
        }
        PlayLayer::togglePracticeMode(practice);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        // m_anticheatSpike has to reach the original function
        if (object != m_anticheatSpike && g_rec.active && opt<bool>("noclip")) {
            g_rec.cheated = true;
            return;
        }
        PlayLayer::destroyPlayer(player, object);
    }

    void levelComplete() {
        if (opt<std::string>("macro") == "record" && !m_isPracticeMode) g_macro.save(m_level);
        if (g_rec.active) {
            g_rec.completed = true;
            g_rec.tailLeft = static_cast<int>(real("tail") * g_rec.fps * g_rec.samples);
        }
        // never submit a noclip or macro run as a real completion
        bool fake = g_rec.cheated || playingMacro();
        bool wasTest = m_isTestMode;
        if (fake) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = wasTest;
    }

    void onQuit() {
        if (g_rec.completed) g_rec.finish();
        else g_rec.abort();
        g_rec.pending = false;
        PlayLayer::onQuit();
    }
};

// fixed time step: every video frame is exactly 1/fps of game time
class $modify(CCScheduler) {
    void update(float dt) {
        if (g_rec.active) dt = 1.f / (g_rec.fps * g_rec.samples);
        CCScheduler::update(dt);
    }
};

class $modify(CCEGLView) {
    void swapBuffers() {
        auto pl = PlayLayer::get();
        if (pl && (g_rec.pending || g_rec.active) && !pl->m_isPaused
            && !typeinfo_cast<CCTransitionScene*>(CCDirector::get()->getRunningScene())) {
            RECT rect{};
            GetClientRect(WindowFromDC(wglGetCurrentDC()), &rect);
            int w = (rect.right - rect.left) & ~1;
            int h = (rect.bottom - rect.top) & ~1;
            if (w > 0 && h > 0) {
                if (g_rec.pending) g_rec.start(pl, w, h);
                if (g_rec.active && (w != g_rec.width || h != g_rec.height)) {
                    g_rec.abort();
                    notify("Window size changed, recording cancelled", NotificationIcon::Warning);
                }
                if (g_rec.active) g_rec.frame(pl);
            }
        }
        CCEGLView::swapBuffers();
    }
};

class $modify(RecorderPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        auto size = CCDirector::get()->getWinSize();

        auto add = [&](char const* text, float x, auto callback) {
            auto sprite = ButtonSprite::create(text);
            sprite->setScale(.5f);
            auto button = CCMenuItemExt::createSpriteExtra(sprite, callback);
            button->setPosition({x, size.height - 14.f});
            menu->addChild(button);
        };
        add("Rec settings", size.width / 2 - 55.f, [](auto) { openSettingsPopup(Mod::get()); });
        add("Videos", size.width / 2 + 55.f, [](auto) {
            fs::path dir = saveDir() / "videos";
            std::error_code ec;
            fs::create_directories(dir, ec);
            std::string utf8 = utils::string::wideToUtf8(dir.wstring());
            utils::file::openFolder(utf8);
        });
        this->addChild(menu, 20);
    }
};
