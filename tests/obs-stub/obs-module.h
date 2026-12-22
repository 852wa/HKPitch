// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 hakoniwa
// obs-module.h（テスト用のにせもの）
//
// plugin-main.cpp を OBS なしでそのまま動かして確かめるための、必要最小限の置き換え（tests/plugin.cpp 専用）。

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

#define MAX_AUDIO_CHANNELS 8
#define MAX_AV_PLANES 8

struct obs_data {
    std::map<std::string, double> values, defaults;
    double get(const char *k) const {
        auto it = values.find(k);
        if (it != values.end())
            return it->second;
        it = defaults.find(k);
        return it != defaults.end() ? it->second : 0.0;
    }
};
using obs_data_t = obs_data;
struct obs_source;
using obs_source_t = obs_source;
struct obs_properties {};
using obs_properties_t = obs_properties;
struct obs_property {};
using obs_property_t = obs_property;
struct audio_t {
    uint32_t sample_rate = 48000;
    size_t channels = 2;
};
struct obs_audio_data {
    uint8_t *data[MAX_AV_PLANES];
    uint32_t frames;
    uint64_t timestamp;
};

inline audio_t g_stub_audio;
inline audio_t *obs_get_audio() { return &g_stub_audio; }
inline uint32_t audio_output_get_sample_rate(const audio_t *a) { return a->sample_rate; }
inline size_t audio_output_get_channels(const audio_t *a) { return a->channels; }

inline double obs_data_get_double(obs_data_t *s, const char *k) { return s->get(k); }
inline long long obs_data_get_int(obs_data_t *s, const char *k) { return (long long)s->get(k); }
inline bool obs_data_get_bool(obs_data_t *s, const char *k) { return s->get(k) != 0; }
inline void obs_data_set_double(obs_data_t *s, const char *k, double v) { s->values[k] = v; }
inline void obs_data_set_int(obs_data_t *s, const char *k, long long v) { s->values[k] = (double)v; }
inline void obs_data_set_bool(obs_data_t *s, const char *k, bool v) { s->values[k] = v; }
inline void obs_data_set_default_double(obs_data_t *s, const char *k, double v) { s->defaults[k] = v; }
inline void obs_data_set_default_int(obs_data_t *s, const char *k, long long v) { s->defaults[k] = (double)v; }
inline void obs_data_set_default_bool(obs_data_t *s, const char *k, bool v) { s->defaults[k] = v; }

enum { OBS_COMBO_TYPE_LIST = 2, OBS_COMBO_FORMAT_INT = 1, OBS_TEXT_INFO = 3 };
enum { OBS_SOURCE_TYPE_FILTER = 1, OBS_SOURCE_AUDIO = 2, LOG_INFO = 300 };

inline obs_properties_t *obs_properties_create() { return new obs_properties; }
inline obs_property_t g_stub_property;
inline obs_property_t *obs_properties_add_bool(obs_properties_t *, const char *, const char *) { return &g_stub_property; }
inline obs_property_t *obs_properties_add_list(obs_properties_t *, const char *, const char *, int, int) { return &g_stub_property; }
inline obs_property_t *obs_properties_add_float_slider(obs_properties_t *, const char *, const char *, double, double, double) { return &g_stub_property; }
inline obs_property_t *obs_properties_add_text(obs_properties_t *, const char *, const char *, int) { return &g_stub_property; }
inline void obs_property_set_long_description(obs_property_t *, const char *) {}
inline void obs_property_float_set_suffix(obs_property_t *, const char *) {}
inline size_t obs_property_list_add_int(obs_property_t *, const char *, long long) { return 0; }
template<typename F> void obs_property_set_modified_callback(obs_property_t *, F) {}

struct obs_source_info {
    const char *id;
    int type;
    uint32_t output_flags;
    const char *(*get_name)(void *);
    void *(*create)(obs_data_t *, obs_source_t *);
    void (*destroy)(void *);
    void (*update)(void *, obs_data_t *);
    void (*get_defaults)(obs_data_t *);
    obs_properties_t *(*get_properties)(void *);
    obs_audio_data *(*filter_audio)(void *, obs_audio_data *);
};
inline obs_source_info g_stub_info;
inline void obs_register_source(obs_source_info *i) { g_stub_info = *i; }

#define blog(level, ...) ((void)0)
#define obs_module_text(s) (s)
#define OBS_DECLARE_MODULE()
#define OBS_MODULE_AUTHOR(s)
#define OBS_MODULE_USE_DEFAULT_LOCALE(a, b)
#define MODULE_EXPORT
