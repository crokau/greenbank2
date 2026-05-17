// tests/test_log.cpp — level/category filtering + spec parsing.
//
// The logger is process-global; each test resets it back to Off + no
// category overrides at the end. We use a string-sink to capture output
// for assertion.

#include <string>
#include <vector>

#include "../core/log.hpp"
#include "test_harness.hpp"

using namespace gb::log;

namespace {

void reset_logger() {
    Logger::instance().set_global_level(Level::Off);
    // Clear per-category overrides by re-setting global; there's no public
    // "clear categories" API, so we set them to a sentinel = Off equivalent.
    // For the tests below we use unique category names per scenario.
}

} // namespace

void run_log() {
    // ---- 1. parse_level basics
    {
        GB_REQUIRE(parse_level("trace") == Level::Trace);
        GB_REQUIRE(parse_level("debug") == Level::Debug);
        GB_REQUIRE(parse_level("info")  == Level::Info);
        GB_REQUIRE(parse_level("warn")  == Level::Warn);
        GB_REQUIRE(parse_level("error") == Level::Error);
        GB_REQUIRE(parse_level("off")   == Level::Off);
    }

    // ---- 2. enabled() respects global level
    {
        reset_logger();
        auto& l = Logger::instance();
        l.set_global_level(Level::Info);
        GB_REQUIRE( l.enabled(Level::Warn,  "logtest_a"));
        GB_REQUIRE( l.enabled(Level::Info,  "logtest_a"));
        GB_REQUIRE(!l.enabled(Level::Debug, "logtest_a"));
        GB_REQUIRE(!l.enabled(Level::Trace, "logtest_a"));
    }

    // ---- 3. per-category override beats global
    {
        reset_logger();
        auto& l = Logger::instance();
        l.set_global_level(Level::Info);
        l.set_category_level("logtest_b", Level::Debug);
        GB_REQUIRE( l.enabled(Level::Debug, "logtest_b"));   // promoted by override
        GB_REQUIRE(!l.enabled(Level::Debug, "logtest_c"));   // global still Info
    }

    // ---- 4. spec parser: global only
    {
        reset_logger();
        auto& l = Logger::instance();
        l.configure("warn");
        GB_REQUIRE(l.global_level() == Level::Warn);
    }

    // ---- 5. spec parser: global + per-category overrides
    {
        reset_logger();
        auto& l = Logger::instance();
        l.configure("error,logtest_d=debug,logtest_e=info");
        GB_REQUIRE(l.global_level()         == Level::Error);
        GB_REQUIRE(l.level_for("logtest_d") == Level::Debug);
        GB_REQUIRE(l.level_for("logtest_e") == Level::Info);
        GB_REQUIRE(l.level_for("not_set")   == Level::Error);   // falls to global
    }

    // ---- 6. emitf goes through the sink, format works
    {
        reset_logger();
        auto& l = Logger::instance();
        l.set_global_level(Level::Info);
        std::vector<std::string> captured;
        l.set_sink([&](std::string_view s) { captured.emplace_back(s); });

        GB_LOG_INFO("logtest_f", "hello %s %d", "world", 42);
        GB_LOG_DEBUG("logtest_f", "should NOT appear");

        GB_REQUIRE_EQ(captured.size(), std::size_t(1));
        GB_REQUIRE(captured[0].find("hello world 42") != std::string::npos);
        GB_REQUIRE(captured[0].find("[INFO ]")        != std::string::npos);
        GB_REQUIRE(captured[0].find("[logtest_f]")    != std::string::npos);

        // Restore default stderr sink.
        l.set_sink(nullptr);
    }

    // ---- 7. macro short-circuits when disabled (no allocation)
    {
        reset_logger();
        auto& l = Logger::instance();
        l.set_global_level(Level::Off);
        std::vector<std::string> captured;
        l.set_sink([&](std::string_view s) { captured.emplace_back(s); });
        // Call macro with format args that would be expensive; verify no emit.
        int side_effect = 0;
        auto bump = [&]() -> const char* { ++side_effect; return "side"; };
        GB_LOG_INFO("logtest_g", "value=%s", bump());
        GB_REQUIRE_EQ(captured.size(), std::size_t(0));
        // The arg is evaluated only inside the if-branch; off → not called.
        GB_REQUIRE_EQ(side_effect, 0);
        l.set_sink(nullptr);
    }

    // Leave the global level Off so subsequent test suites are quiet.
    reset_logger();
}
