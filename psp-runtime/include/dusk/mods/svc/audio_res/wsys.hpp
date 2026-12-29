#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

#include "JSystem/JAudio2/JASWaveInfo.h"
#include "mods/svc/audio_res.h"

namespace dusk::mods::svc::audio_res::wsys {

struct SampleDataBuf {
    virtual ~SampleDataBuf() = default;
    [[nodiscard]] virtual std::span<std::byte const> get_data() const = 0;
    [[nodiscard]] size_t size() const { return get_data().size(); }
};

struct AudioWaveKey {
    AudioWaveBank bank;
    u32 wave_id;

    AudioWaveKey(AudioWaveBank b, u32 w) : bank(b), wave_id(w) {}

    [[nodiscard]] bool operator==(const AudioWaveKey& other) const {
        return other.bank == bank && other.wave_id == wave_id;
    }
};

struct AudioWaveKeyHash {
    size_t operator()(const AudioWaveKey& k) const noexcept {
        return (static_cast<size_t>(k.bank) << 24) ^ static_cast<size_t>(k.wave_id);
    }
};

struct AudioWaveReplacementValue : JASWaveHandle {
    AudioWaveReplacementValue(const JASWaveInfo& wi, std::shared_ptr<SampleDataBuf> d)
        : wave_info(wi), data(std::move(d)) {}
    ~AudioWaveReplacementValue() override = default;
    [[nodiscard]] const JASWaveInfo* getWaveInfo() const override { return &wave_info; }
    [[nodiscard]] intptr_t getWavePtr() const override { return 0; }
    [[nodiscard]] void const* getAramBaseAddress() const override { return nullptr; }
    [[nodiscard]] std::unique_ptr<JASSampleDataReference> getSampleReference() const override { return nullptr; }

    JASWaveInfo wave_info;
    std::shared_ptr<SampleDataBuf> data;
};

struct DummyMutex {
    void lock() noexcept {}
    void unlock() noexcept {}
};

extern std::unordered_map<AudioWaveKey, AudioWaveReplacementValue, AudioWaveKeyHash> s_replacements;
extern DummyMutex s_replacements_mutex;

} // namespace dusk::mods::svc::audio_res::wsys
