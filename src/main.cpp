#include <Geode/Geode.hpp>

using namespace geode::prelude;

$on_mod(Loaded) {
    auto mod = Mod::get();

    const auto fps = mod->getSettingValue<int64_t>("capture_fps");
    const auto width = mod->getSettingValue<int64_t>("capture_width");
    const auto height = mod->getSettingValue<int64_t>("capture_height");
    const auto bitrate = mod->getSettingValue<int64_t>("bitrate_mbps");

    log::info("Karma Showcase Studio {} loaded", mod->getVersion().toString());
    log::info("Render profile requested: {}x{} @ {} FPS, {} Mbps", width, height, fps, bitrate);
    log::warn("Capture backend is not yet implemented: this build does not record or export video.");
    log::warn("Glow/Bloom toggles are profile placeholders; no RTX/path-tracing renderer is provided.");
}
