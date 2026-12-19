// venue/hl_native_venue.cpp — HyperliquidNativeVenue impl.

#include "hl_native_venue.hpp"
#include "../core/log.hpp"

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <span>
#include <thread>

namespace gb::venue::hlnative {

namespace {
std::int64_t now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
} // namespace

HyperliquidNativeVenue::HyperliquidNativeVenue(Config cfg) : cfg_(std::move(cfg)) {
    // Recorder
    if (cfg_.record_to.has_value()) {
        std::vector<Recorder::SymbolSpec> specs;
        specs.reserve(cfg_.markets.size());
        for (const auto& m : cfg_.markets) {
            specs.push_back({m.symbol, m.tick_size, m.lot_size});
        }
        recorder_.emplace(*cfg_.record_to,
                            std::span<const Recorder::SymbolSpec>(specs));
    }

    // MdClient — coin list, tick/lot mirror
    MdClient::Config md_cfg{};
    for (const auto& m : cfg_.markets) {
        md_cfg.markets.push_back(
            MdMarket{m.id, m.symbol, m.tick_size, m.lot_size});
    }
    md_cfg.sink = [this](const Event& e) { this->on_event(e); };
    md_ = std::make_unique<MdClient>(std::move(md_cfg));

    // OeClient
    OeClient::Config oe_cfg{};
    oe_cfg.priv_hex   = cfg_.priv_hex;
    oe_cfg.addr_hex   = cfg_.addr_hex;
    oe_cfg.is_mainnet = cfg_.is_mainnet;
    oe_cfg.no_trade   = cfg_.no_trade;
    oe_cfg.post_only  = cfg_.post_only;
    oe_cfg.submit_min_interval_ns = cfg_.submit_min_interval_ns;
    oe_cfg.builder_address        = cfg_.builder_address;
    oe_cfg.builder_fee_tenths_bps = cfg_.builder_fee_tenths_bps;
    for (const auto& m : cfg_.markets) {
        oe_cfg.markets.push_back(
            OeMarket{m.id, m.symbol, m.asset_idx, m.sz_decimals,
                      m.px_decimals, m.tick_size, m.lot_size});
    }
    oe_cfg.sink = [this](const Event& e) { this->on_event(e); };
    oe_ = std::make_unique<OeClient>(std::move(oe_cfg));

    md_->start();
    oe_->start();
}

HyperliquidNativeVenue::~HyperliquidNativeVenue() {
    shutdown();
}

std::string HyperliquidNativeVenue::seed_positions_csv() {
    if (!oe_) return {};
    const auto snap = oe_->poll_account_state();
    if (!snap.valid) return {};
    std::string csv;
    for (const auto& pos : snap.positions) {
        if (pos.szi == 0.0) continue;
        for (const auto& m : cfg_.markets) {
            if (m.symbol != pos.coin || m.lot_size <= 0.0) continue;
            const long long lots = std::llround(pos.szi / m.lot_size);
            if (lots == 0) break;
            char buf[80];
            std::snprintf(buf, sizeof buf, "%s%u:%lld:%.6f",
                          csv.empty() ? "" : ",",
                          static_cast<unsigned>(m.id.v), lots, pos.entry_px);
            csv += buf;
            break;
        }
    }
    return csv;
}

void HyperliquidNativeVenue::shutdown() noexcept {
    if (shutting_down_) return;
    shutting_down_ = true;
    // Best-effort cancel of all open orders BEFORE tearing down the OE WS
    // so the exchange doesn't keep resting orders that have no live owner.
    // Critical for safety: a killed bot must not leave stale quotes on the
    // book that can fill against price moves no one is watching.
    if (oe_) {
        try { oe_->cancel_all_open(); }
        catch (const std::exception& e) {
            GB_LOG_WARN("venue", "cancel_all_open exception: %s", e.what());
        }
    }
    if (md_) md_->stop();
    if (oe_) oe_->stop();
    if (recorder_) recorder_->close();
}

void HyperliquidNativeVenue::on_event(const Event& e) {
    if (recorder_) recorder_->record(e);
    std::lock_guard<std::mutex> g(q_mu_);
    q_.push(e);
}

void HyperliquidNativeVenue::emit_now(const Event& e) {
    if (handler_) handler_(handler_ctx_, e);
}

void HyperliquidNativeVenue::submit(const Action& a) {
    // OeClient.submit is blocking REST; run on the calling thread (the POMS
    // dispatch thread). Latency is single-digit ms in practice — acceptable
    // for v2 today. A follow-up could offload to a dedicated OE worker.
    std::visit([this](const auto& act) {
        using T = std::decay_t<decltype(act)>;
        if constexpr (std::is_same_v<T, OrderIntent>) {
            (void)oe_->submit(act);
        } else if constexpr (std::is_same_v<T, Cancel>) {
            (void)oe_->cancel(act);
        }
    }, a);
}

void HyperliquidNativeVenue::run_dispatch() {
    last_hb_ns_ = now_ns();
    while (!shutting_down_) {
        // Periodic account reconciliation. MUST run on every iteration (not
        // only when the event queue is idle) because in live trading the
        // MD stream is rarely idle for long enough — the 2026-06-03 run
        // never hit the idle branch over 24h, so account state was never
        // logged once. Cadence-gated by account_poll_ns; cheap when not due.
        const std::int64_t now = now_ns();
        if (cfg_.account_poll_ns > 0 && oe_ &&
            now - last_acct_poll_ns_ >= cfg_.account_poll_ns) {
            last_acct_poll_ns_ = now;
            (void)oe_->poll_account_state();  // logs aggregated breakdown internally
        }

        Event ev;
        bool got = false;
        {
            std::lock_guard<std::mutex> g(q_mu_);
            if (!q_.empty()) { ev = std::move(q_.front()); q_.pop(); got = true; }
        }
        if (got) { emit_now(ev); continue; }

        // No event right now — emit heartbeat Tick if due, otherwise short sleep.
        if (now - last_hb_ns_ >= cfg_.heartbeat_ns) {
            last_hb_ns_ = now;
            Tick t{TsNs{now}};
            emit_now(Event{t});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // Drain remaining queue on shutdown so audit log catches everything.
    while (true) {
        Event ev;
        {
            std::lock_guard<std::mutex> g(q_mu_);
            if (q_.empty()) break;
            ev = std::move(q_.front()); q_.pop();
        }
        emit_now(ev);
    }
}

} // namespace gb::venue::hlnative
