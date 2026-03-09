#include "pch.h"

namespace logger = SKSE::log;

// ---------------------------------------------------------------------------
// MidAirShouts
//
// Removes vanilla restrictions that prevent the player from shouting while
// falling, swimming, or casting a spell.
//
// Hook TBD — locate shout-validation function in Ghidra, then patch the
// state-check branch(es) that gate FUS RO DA on ground/water/spell-equip.
// ---------------------------------------------------------------------------

namespace {

    // TODO: Add shout-validation hook after Ghidra analysis.

}  // namespace

// ---------------------------------------------------------------------------
// SKSE plugin boilerplate
// ---------------------------------------------------------------------------

void InitLogger()
{
    auto path = SKSE::log::log_directory();
    if (!path) {
        SKSE::stl::report_and_fail("Unable to locate SKSE log directory.");
    }
    *path /= SKSE::PluginDeclaration::GetSingleton()->GetName();
    *path += L".log";

    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
    auto log  = std::make_shared<spdlog::logger>("global", std::move(sink));

    log->set_level(spdlog::level::info);
    log->flush_on(spdlog::level::info);

    spdlog::set_default_logger(std::move(log));
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    SKSE::Init(a_skse);
    InitLogger();

    auto* plugin = SKSE::PluginDeclaration::GetSingleton();
    logger::info("MidAirShouts v{} loaded", plugin->GetVersion());

    return true;
}
