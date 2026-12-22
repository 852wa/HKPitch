// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 hakoniwa
// plugin-main.cpp
//
// OBS の音声フィルタ「HKPitch」（声のピッチ・フォルマント変換）。音の加工は voice-filter.cpp が行い、
// ここは OBS とのやりとり（設定画面・時刻・スレッドの守り）だけを受け持つ。

#include <obs-module.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <vector>

#include "voice-filter.h"

OBS_DECLARE_MODULE()
OBS_MODULE_AUTHOR("hakoniwa")
OBS_MODULE_USE_DEFAULT_LOCALE("HKPitch", "en-US")

#define T_(s) obs_module_text(s)

#define S_PAKITTO "pakitto"
#define S_HAKKIRI "hakkiri"
#define S_PRESET "preset"
#define S_PITCH "pitch"
#define S_FORMANT "formant"
#define S_QUALITY "quality"
#define S_MIX "mix"
#define S_GAIN "gain"

namespace {

constexpr size_t kMaxChannels = MAX_AUDIO_CHANNELS;

// どれも声向けの PSOLA。違いは遅延だけ（短いほど遅れは減るが、低い声や声の出だしが少し苦しくなる）
enum Mode { kQuality = 0, kBalanced = 1, kLowLatency = 2 };
double mode_latency(int mode) {
    return mode == kLowLatency ? 0.020 : mode == kBalanced ? 0.024 : 0.032;
}

struct Preset {
    const char *label;
    double pitch, formant;
};

// 0 番は「手動」。選ぶと値を入れて手動に戻る（あとから自由に微調整できる）
// 0 番の「手動」のあとは、声の高い順
const Preset kPresets[] = {
    {"HKPitch.Preset.Custom", 0, 0},     {"HKPitch.Preset.Child", 4, 2},
    {"HKPitch.Preset.Girl", 2, 1},       {"HKPitch.Preset.Polite", 1, 0.5},
    {"HKPitch.Preset.Reset", 0, 0},      {"HKPitch.Preset.Boy", -2, -1},
    {"HKPitch.Preset.Man", -4, -2},      {"HKPitch.Preset.DeepMan", -8, -4},
};

struct Filter {
    obs_source_t *context = nullptr;

    // 設定の更新どうしの順番を守る。音声スレッドは取らない
    std::mutex update_mtx;
    uint32_t sample_rate = 0;
    int quality = -1;
    size_t channels = 0;

    // 音声スレッドと共有するもの。確保や解放など時間のかかることは、この外でやる
    std::mutex mtx;
    std::unique_ptr<pf::VoiceFilter> voice;
    bool started = false;
    uint64_t next_ts = 0; // 次に来るはずの音の時刻
};

const char *pf_name(void *) {
    return T_("HKPitch.Name");
}

// 範囲外の値は obs-websocket や手で書いた設定ファイルから入りうるので、画面と同じ範囲に収める
double get_clamped(obs_data_t *s, const char *key, double lo, double hi) {
    return std::clamp(obs_data_get_double(s, key), lo, hi);
}

void pf_update(void *data, obs_data_t *s) {
    auto *f = static_cast<Filter *>(data);
    const uint32_t sr = audio_output_get_sample_rate(obs_get_audio());
    const size_t chs = std::clamp<size_t>(audio_output_get_channels(obs_get_audio()), 1, kMaxChannels);
    const int quality = (int)std::clamp<long long>(obs_data_get_int(s, S_QUALITY), kQuality, kLowLatency);

    pf::ShifterParams p;
    p.pitch_ratio = (float)std::pow(2.0, get_clamped(s, S_PITCH, -24.0, 24.0) / 12.0);
    p.formant_ratio = (float)std::pow(2.0, get_clamped(s, S_FORMANT, -12.0, 12.0) / 12.0);
    p.mix = (float)(get_clamped(s, S_MIX, 0.0, 100.0) / 100.0);
    p.gain = (float)std::pow(10.0, get_clamped(s, S_GAIN, -24.0, 24.0) / 20.0);
    // ぱきっと＝中域を 0 倍（OBS の 3 バンドの最小 -20dB よりさらに深く）、はっきり＝中域 -10dB
    const bool pakitto = obs_data_get_bool(s, S_PAKITTO);
    const bool hakkiri = obs_data_get_bool(s, S_HAKKIRI);
    const float mid_gain = pakitto ? 0.0f : hakkiri ? (float)std::pow(10.0, -10.0 / 20.0) : 1.0f;

    std::lock_guard<std::mutex> update_lock(f->update_mtx);
    std::unique_ptr<pf::VoiceFilter> voice;
    std::unique_ptr<pf::ShifterBank> bank;
    std::vector<std::unique_ptr<pf::ShifterBank>> trash;
    trash.reserve(4);
    if (sr != f->sample_rate || chs != f->channels)
        voice = std::make_unique<pf::VoiceFilter>(sr, (int)chs, mode_latency(quality), p, mid_gain);
    else if (quality != f->quality)
        bank = std::make_unique<pf::ShifterBank>(sr, (int)chs, mode_latency(quality), p);
    f->sample_rate = sr;
    f->channels = chs;
    f->quality = quality;

    // 古い方は voice と trash に入るので、ロックを放したあとに解放される
    std::lock_guard<std::mutex> lock(f->mtx);
    if (voice) {
        f->voice.swap(voice);
        f->started = false;
    } else {
        f->voice->set_params(p, mid_gain);
        if (bank)
            f->voice->switch_bank(std::move(bank), trash);
    }
}

void *pf_create(obs_data_t *settings, obs_source_t *source) {
    auto *f = new Filter();
    f->context = source;
    pf_update(f, settings);
    return f;
}

void pf_destroy(void *data) {
    delete static_cast<Filter *>(data);
}

obs_audio_data *pf_filter_audio(void *data, obs_audio_data *audio) {
    auto *f = static_cast<Filter *>(data);
    const uint32_t frames = audio->frames;
    if (frames == 0)
        return audio;

    std::lock_guard<std::mutex> lock(f->mtx);

    // 時刻が大きく飛んだ（長い中断や、やり直し）あとは、前の音の残りが混ざらないように空にする。
    // 少し前後に揺れるだけなら続きとして扱う（空にすると、遅延のぶん音が途切れてしまう）
    if (f->started) {
        const uint64_t gap = audio->timestamp > f->next_ts ? audio->timestamp - f->next_ts : f->next_ts - audio->timestamp;
        if (gap > 500000000ULL)
            f->voice->reset();
    }
    f->started = true;
    f->next_ts = audio->timestamp + (f->sample_rate ? (uint64_t)frames * 1000000000ULL / f->sample_rate : 0);

    float *ch[kMaxChannels] = {};
    for (size_t c = 0; c < f->channels; ++c)
        ch[c] = reinterpret_cast<float *>(audio->data[c]);
    f->voice->process(ch, (int)frames);
    return audio;
}

void pf_defaults(obs_data_t *s) {
    obs_data_set_default_bool(s, S_PAKITTO, true);
    obs_data_set_default_bool(s, S_HAKKIRI, false);
    obs_data_set_default_int(s, S_PRESET, 0);
    obs_data_set_default_double(s, S_PITCH, 0.0);
    obs_data_set_default_double(s, S_FORMANT, 0.0);
    obs_data_set_default_int(s, S_QUALITY, kQuality);
    obs_data_set_default_double(s, S_MIX, 100.0);
    obs_data_set_default_double(s, S_GAIN, 0.0);
}

// ぱきっととはっきりは片方だけ。オンにした方を残して、もう片方を切る
bool pakitto_changed(obs_properties_t *, obs_property_t *, obs_data_t *s) {
    if (obs_data_get_bool(s, S_PAKITTO) && obs_data_get_bool(s, S_HAKKIRI)) {
        obs_data_set_bool(s, S_HAKKIRI, false);
        return true;
    }
    return false;
}

bool hakkiri_changed(obs_properties_t *, obs_property_t *, obs_data_t *s) {
    if (obs_data_get_bool(s, S_HAKKIRI) && obs_data_get_bool(s, S_PAKITTO)) {
        obs_data_set_bool(s, S_PAKITTO, false);
        return true;
    }
    return false;
}

bool preset_changed(obs_properties_t *, obs_property_t *, obs_data_t *s) {
    const long long i = obs_data_get_int(s, S_PRESET);
    if (i <= 0 || i >= (long long)(sizeof kPresets / sizeof kPresets[0]))
        return false;
    obs_data_set_double(s, S_PITCH, kPresets[i].pitch);
    obs_data_set_double(s, S_FORMANT, kPresets[i].formant);
    obs_data_set_int(s, S_PRESET, 0);
    return true;
}

obs_properties_t *pf_properties(void *) {
    obs_properties_t *props = obs_properties_create();

    obs_property_t *pk = obs_properties_add_bool(props, S_PAKITTO, T_("HKPitch.Pakitto"));
    obs_property_set_long_description(pk, T_("HKPitch.Pakitto.Help"));
    obs_property_set_modified_callback(pk, pakitto_changed);
    obs_property_t *hk = obs_properties_add_bool(props, S_HAKKIRI, T_("HKPitch.Hakkiri"));
    obs_property_set_long_description(hk, T_("HKPitch.Hakkiri.Help"));
    obs_property_set_modified_callback(hk, hakkiri_changed);

    obs_property_t *preset = obs_properties_add_list(props, S_PRESET, T_("HKPitch.Preset"), OBS_COMBO_TYPE_LIST,
                                                     OBS_COMBO_FORMAT_INT);
    for (size_t i = 0; i < sizeof kPresets / sizeof kPresets[0]; ++i)
        obs_property_list_add_int(preset, T_(kPresets[i].label), (long long)i);
    obs_property_set_modified_callback(preset, preset_changed);

    obs_property_t *p = obs_properties_add_float_slider(props, S_PITCH, T_("HKPitch.Pitch"), -24.0, 24.0, 0.1);
    obs_property_float_set_suffix(p, T_("HKPitch.Semitones"));
    obs_property_set_long_description(p, T_("HKPitch.Pitch.Help"));

    p = obs_properties_add_float_slider(props, S_FORMANT, T_("HKPitch.Formant"), -12.0, 12.0, 0.1);
    obs_property_float_set_suffix(p, T_("HKPitch.Semitones"));
    obs_property_set_long_description(p, T_("HKPitch.Formant.Help"));

    p = obs_properties_add_list(props, S_QUALITY, T_("HKPitch.Quality"), OBS_COMBO_TYPE_LIST,
                                OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(p, T_("HKPitch.Quality.High"), kQuality);
    obs_property_list_add_int(p, T_("HKPitch.Quality.Balanced"), kBalanced);
    obs_property_list_add_int(p, T_("HKPitch.Quality.Low"), kLowLatency);
    obs_property_set_long_description(p, T_("HKPitch.Quality.Help"));

    p = obs_properties_add_float_slider(props, S_MIX, T_("HKPitch.Mix"), 0.0, 100.0, 1.0);
    obs_property_float_set_suffix(p, "%");

    p = obs_properties_add_float_slider(props, S_GAIN, T_("HKPitch.Gain"), -24.0, 24.0, 0.1);
    obs_property_float_set_suffix(p, " dB");

    obs_properties_add_text(props, "info", T_("HKPitch.Info"), OBS_TEXT_INFO);
    return props;
}

} // namespace

bool obs_module_load(void) {
    static obs_source_info info = {};
    info.id = "hkpitch_filter";
    info.type = OBS_SOURCE_TYPE_FILTER;
    info.output_flags = OBS_SOURCE_AUDIO;
    info.get_name = pf_name;
    info.create = pf_create;
    info.destroy = pf_destroy;
    info.update = pf_update;
    info.get_defaults = pf_defaults;
    info.get_properties = pf_properties;
    info.filter_audio = pf_filter_audio;
    obs_register_source(&info);
    blog(LOG_INFO, "[HKPitch] loaded (version %s)", HKPITCH_VERSION);
    return true;
}

MODULE_EXPORT const char *obs_module_description(void) {
    return "HKPitch - natural pitch & formant shifter for voice (https://github.com/852wa/HKPitch)";
}
