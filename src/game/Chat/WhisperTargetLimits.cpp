#include "WhisperTargetLimits.h"
#include <algorithm>
#include <memory>
#include "WorldSession.h"
#include "Database/DatabaseEnv.h"
#include "World.h"
#include "Config/Config.h"

#include <atomic>
#include <chrono>
#include <utility>
#include <vector>

// D3-b (planner 2026-12-19): every session ran a synchronous whisper_targets SELECT in its constructor, so every bot
// login paid one on the world thread (about 3,000 per start). A bot never reaches can_whisper: the module sends its
// whispers straight to the receiver (PlayerbotAI::Whisper), not through HandleMessagechatOpcode. mangosd.conf
// WhisperTargets.HeadlessSkip 1 (read once, default 0): a headless session neither loads nor saves its targets (the
// set stays empty in memory, and its logout no longer DELETEs the account's rows). Probe, always on: the loads' count,
// summed and max microseconds (steady_clock; the ms clock ticks at ~16 ms), printed and cleared with map 0's COREPROF
// lines (Map.cpp).
std::atomic<uint64> g_whisperLoads{0};
std::atomic<uint64> g_whisperLoadUs{0};
std::atomic<uint64> g_whisperLoadMaxUs{0};
std::atomic<uint64> g_whisperHeadlessSkipped{0};

namespace
{
bool SkipForHeadless(WorldSession const* sess)
{
    static bool const on = sConfig.GetBoolDefault("WhisperTargets.HeadlessSkip", false);
    // WorldSession::m_transport is declared (and so initialised) before _whisper_targets.
    return on && sess && sess->IsHeadless();
}
} // namespace

WhisperTargetLimits::WhisperTargetLimits(std::uint32_t account_id, std::uint32_t max_targets, std::uint32_t bypass_level, std::uint32_t decay, WorldSession* sess)
    : account_id_(account_id), max_targets_(max_targets), bypass_level_(bypass_level), decay_(decay), _sess(sess)
{
    if (SkipForHeadless(sess))
    {
        g_whisperHeadlessSkipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto const start = std::chrono::steady_clock::now();
    load_targets();
    uint64 const us = uint64(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    g_whisperLoads.fetch_add(1, std::memory_order_relaxed);
    g_whisperLoadUs.fetch_add(us, std::memory_order_relaxed);
    uint64 seen = g_whisperLoadMaxUs.load(std::memory_order_relaxed);
    while (us > seen && !g_whisperLoadMaxUs.compare_exchange_weak(seen, us, std::memory_order_relaxed))
        ;
}

WhisperTargetLimits::~WhisperTargetLimits()
{
    if (SkipForHeadless(_sess))
        return;
    save_targets();
}

void WhisperTargetLimits::save_targets()
{
    // The callback runs on a DB delay thread after the DELETE, when this object (a WorldSession member, saved from its
    // destructor) is gone. It captures the account id and a copy of this session's targets, taken here while the object
    // is alive on the destroying thread, and writes that copy: the departing session's set is the account's last state
    // for this logout (a newer session on the account writes its own at its own logout). It used to read account_id_
    // through a captured this (use-after-free) and to call sWorld.FindSession and read a live session's targets_ from
    // the delay thread while the world thread could change them (a data race).
    std::uint32_t const accountId = account_id_;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> const snapshot(targets_.begin(), targets_.end());
    std::function<void(bool)> callback = [accountId, snapshot](bool /*result*/)
    {
        for (const auto& target : snapshot)
            CharacterDatabase.PExecute("INSERT INTO `whisper_targets` (`account`, `target_guid`, `time`) VALUES (%u, %u, %llu)", accountId, target.first, (unsigned long long)target.second);
    };

    CharacterDatabase.PExecuteCallback("DELETE FROM `whisper_targets` WHERE `account` = %u", &callback, account_id_);


}

void WhisperTargetLimits::load_targets()
{
    auto res = std::unique_ptr<QueryResult>(CharacterDatabase.PQuery("SELECT `target_guid`, `time` FROM `whisper_targets` WHERE `account` = %u", account_id_));

    if (!res)
        return;

    do {
        auto fields = res->Fetch();
        targets_[fields[0].GetUInt32()] = fields[1].GetUInt64();
    } while (res->NextRow());
}

bool WhisperTargetLimits::can_whisper(const std::uint32_t target_guid, const std::uint32_t level)
{
    if (level >= bypass_level_ || !max_targets_)
        return true;

    const auto it = targets_.find(target_guid);

    if (it != targets_.end())
        return true;

    const auto time = std::time(nullptr);

    if (targets_.size() >= max_targets_)
        target_decay(time);

    if (targets_.size() >= max_targets_)
        return false;

    targets_[target_guid] = time;
    return true;
}

void WhisperTargetLimits::target_decay(const std::time_t& time)
{
    for (auto it = std::begin(targets_); it != end(targets_);)
    {
        if ((time - it->second) >= decay_)
            it = targets_.erase(it);
        else
            ++it;
    }
}
