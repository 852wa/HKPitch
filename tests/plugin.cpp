// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 hakoniwa
// plugin.cpp
//
// OBS フィルタとしてのふるまい（設定の切り替え・チャンネル・異常な入力・時刻の飛び）を OBS なしで確かめる。
// plugin-main.cpp を、にせの obs-module.h と組み合わせてそのまま動かす。
//   plugin                 … 全部
//   plugin [テスト名]      … 一つだけ（名前は main の表を参照）

#define HKPITCH_VERSION "test"
#include "../src/plugin-main.cpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <new>
#include <random>
#include <thread>
#include <vector>

// ---------------------------------------------------------------- 音声スレッドでのメモリ確保を数える

static thread_local bool t_count = false;
static thread_local int t_allocs = 0;

void *operator new(std::size_t n) {
    if (t_count)
        ++t_allocs;
    if (void *p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

namespace {

constexpr double kPi = 3.14159265358979323846;
int g_fail = 0;

void check(bool ok, const char *fmt, double a = 0, double b = 0, double c = 0) {
    char msg[300];
    std::snprintf(msg, sizeof msg, fmt, a, b, c);
    std::printf("  [%s] %s\n", ok ? " OK " : "FAIL", msg);
    if (!ok)
        ++g_fail;
}

using Sig = std::vector<float>;
using Multi = std::vector<Sig>;

// /fp:fast では std::isfinite が省かれることがあるので、ビットで見る
bool finite_bits(float v) {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    return (u & 0x7f800000u) != 0x7f800000u;
}
double max_abs(const Sig &x, size_t from, size_t to) {
    double m = 0;
    for (size_t i = from; i < to; ++i)
        m = finite_bits(x[i]) ? std::max(m, (double)std::fabs(x[i])) : 1e30;
    return m;
}
double db(double r) { return 20 * std::log10(r + 1e-12); }
double error_db(const Sig &y, const Sig &ref, size_t from, size_t to) {
    double e = 0, r = 0;
    for (size_t i = from; i < to; ++i) {
        const double v = finite_bits(y[i]) ? y[i] : 1e6;
        e += (v - ref[i]) * (v - ref[i]);
        r += (double)ref[i] * ref[i];
    }
    return 10 * std::log10(e / (r + 1e-20) + 1e-20);
}

// 4kHz までの倍音だけの母音（高い所が静かなので、プツッという音を見つけやすい）
Sig vowel(int sr, double sec, double f0, double vibrato_cents = 0, double amp = 0.3) {
    const double fm[3] = {700, 1200, 2600};
    Sig x((size_t)(sr * sec));
    double ph = 0;
    for (size_t i = 0; i < x.size(); ++i) {
        const double hz = f0 * std::pow(2.0, vibrato_cents * std::sin(2 * kPi * 5 * i / sr) / 1200);
        ph += 2 * kPi * hz / sr;
        double v = 0;
        for (int h = 1; h * f0 < 4000; ++h) {
            double a = 0;
            for (int k = 0; k < 3; ++k) {
                const double d = (h * f0 - fm[k]) / 110;
                a += std::pow(0.6, k) / (1 + d * d);
            }
            v += (a + 0.05) / std::sqrt(h * f0 / 100) * std::sin(h * ph + 0.37 * h * h);
        }
        x[i] = (float)v;
    }
    const double m = max_abs(x, 0, x.size());
    for (float &v : x)
        v = (float)(v * amp / m);
    return x;
}

double f0_of(const Sig &y, int sr, size_t from, double lo, double hi) {
    const int win = sr / 10;
    double best = -2, hz = 0;
    std::vector<double> r;
    const int l0 = (int)(sr / hi), l1 = (int)(sr / lo) + 1;
    for (int lag = l0; lag <= l1; ++lag) {
        double a = 0, e0 = 1e-20, e1 = 1e-20;
        for (int i = 0; i < win; ++i) {
            a += (double)y[from + i] * y[from + i + lag];
            e0 += (double)y[from + i] * y[from + i];
            e1 += (double)y[from + i + lag] * y[from + i + lag];
        }
        r.push_back(a / std::sqrt(e0 * e1));
        best = std::max(best, r.back());
    }
    for (size_t k = 1; k + 1 < r.size(); ++k)
        if (r[k] > best - 0.03 && r[k] >= r[k - 1] && r[k] >= r[k + 1]) {
            const double den = r[k - 1] - 2 * r[k] + r[k + 1];
            hz = sr / (l0 + k + (den < 0 ? 0.5 * (r[k - 1] - r[k + 1]) / den : 0.0));
            break;
        }
    return hz;
}
double cents(double a, double b) { return a > 0 ? std::fabs(1200 * std::log2(a / b)) : 9999; }

struct Rig {
    obs_data_t s;
    void *f = nullptr;
    int sr;
    uint64_t ts = 1000000000ULL;
    int allocs = 0;

    Rig(int sample_rate, size_t channels, const std::map<std::string, double> &set) : sr(sample_rate) {
        g_stub_audio.sample_rate = sample_rate;
        g_stub_audio.channels = channels;
        obs_module_load();
        g_stub_info.get_defaults(&s);
        for (auto &kv : set)
            s.values[kv.first] = kv.second;
        f = g_stub_info.create(&s, nullptr);
    }
    ~Rig() { g_stub_info.destroy(f); }
    void set(const char *k, double v) {
        s.values[k] = v;
        g_stub_info.update(f, &s);
    }
    // before(i) は i サンプル目のブロックの直前に呼ばれる
    Multi run(const Multi &in, int block = 480, const std::function<void(size_t)> &before = {}) {
        Multi y = in;
        for (size_t i = 0; i < in[0].size(); i += block) {
            if (before)
                before(i);
            obs_audio_data a = {};
            a.frames = (uint32_t)std::min<size_t>(block, in[0].size() - i);
            a.timestamp = ts;
            for (size_t c = 0; c < y.size(); ++c)
                a.data[c] = (uint8_t *)(y[c].data() + i);
            t_allocs = 0;
            t_count = true;
            g_stub_info.filter_audio(f, &a);
            t_count = false;
            allocs += t_allocs;
            ts += (uint64_t)a.frames * 1000000000ULL / sr;
        }
        return y;
    }
};

// プツッという音の大きさ：4 階差分の最大を、まわりのふつうの所と比べる（dB。0 前後ならプツッと言わない）
double click_db(const Sig &y, size_t at, size_t len, int sr) {
    auto peak = [&](size_t from, size_t to) {
        double m = 0;
        for (size_t i = from + 4; i < to; ++i)
            m = std::max(m, std::fabs((double)y[i] - 4.0 * y[i - 1] + 6.0 * y[i - 2] - 4.0 * y[i - 3] + y[i - 4]));
        return m;
    };
    return db(peak(at, at + len) / std::max(peak(at - sr / 4, at - 4), peak(at + len, at + len + sr / 4)));
}

// ---------------------------------------------------------------- テスト

void test_nan() {
    std::printf("\n■ 壊れた値（NaN・無限大・巨大な値）が入っても、あとに引きずらないか\n");
    const int sr = 48000;
    const Sig x = vowel(sr, 1.5, 150);
    for (int pk = 0; pk < 2; ++pk) {
        const std::map<std::string, double> set = {{"pakitto", (double)pk}, {"pitch", 4}};
        const Sig ref = Rig(sr, 1, set).run({x})[0];
        const float bad[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -1e30f};
        for (int k = 0; k < 3; ++k) {
            Sig z = x;
            z[sr / 2] = bad[k];
            const Sig y = Rig(sr, 1, set).run({z})[0];
            const double peak = max_abs(y, 0, y.size());
            const double f = f0_of(y, sr, sr, 100, 400);
            const double lv = db(max_abs(y, sr, y.size()) / max_abs(ref, sr, ref.size()));
            check(peak < 200 && cents(f, 150 * std::pow(2.0, 4 / 12.0)) < 10 && std::fabs(lv) < 1,
                  "ぱきっと=%.0f 異常値 %.0f 番: 0.5 秒後の音量差 %.1f dB", pk, k, lv);
        }
    }
}

void test_alloc() {
    std::printf("\n■ 音声スレッドでメモリを確保しないか（待たされて音が途切れる原因になる）\n");
    const int sr = 48000;
    const Sig a = vowel(sr, 1.0, 120, 40), b = vowel(sr, 1.0, 180, 40);
    Rig r(sr, 2, {{"pitch", 4}});
    r.run({a, a});
    check(r.allocs == 0, "左右同じ音: %.0f 回", r.allocs);
    r.allocs = 0;
    r.run({a, b});
    check(r.allocs == 0, "左右別の音: %.0f 回", r.allocs);
    r.allocs = 0;
    r.run({a, b}, 480, [&](size_t i) {
        if (i % 9600 == 0)
            r.set("quality", (double)(i / 9600 % 3));
    });
    check(r.allocs == 0, "処理モードを切り替えながら: %.0f 回", r.allocs);
}

void test_click() {
    std::printf("\n■ 設定を動かしたときにプツッと言わないか（まわりと比べた 4 階差分の最大、dB）\n");
    const int sr = 48000;
    const Sig x = vowel(sr, 2.0, 150);
    struct Case {
        const char *name, *key;
        double from, to;
        std::map<std::string, double> base;
    } cases[] = {
        {"出力の音量 0 → -18dB", "gain", 0, -18, {{"pakitto", 0}, {"pitch", 4}}},
        {"出力の音量 -18 → 0dB", "gain", -18, 0, {{"pakitto", 0}, {"pitch", 4}}},
        {"割合 100 → 0%%", "mix", 100, 0, {{"pakitto", 0}, {"pitch", 4}}},
        {"割合 0 → 100%%", "mix", 0, 100, {{"pakitto", 0}, {"pitch", 4}}},
        {"ぱきっと 切 → 入", "pakitto", 0, 1, {{"pitch", 4}}},
        {"ぱきっと 入 → 切", "pakitto", 1, 0, {{"pitch", 4}}},
        {"はっきり 切 → 入", "hakkiri", 0, 1, {{"pakitto", 0}, {"pitch", 4}}},
        {"高品質 → 低遅延", "quality", 0, 2, {{"pakitto", 0}, {"pitch", 4}}},
        {"低遅延 → 高品質", "quality", 2, 0, {{"pakitto", 0}, {"pitch", 4}}},
        {"ピッチ -12 → +12", "pitch", -12, 12, {{"pakitto", 0}}},
        {"フォルマント -6 → +6", "formant", -6, 6, {{"pakitto", 0}}},
    };
    for (auto &c : cases) {
        double worst = -99, quiet = 99;
        for (int off = 0; off < 8; ++off) { // 波形のどこで切り替わっても
            auto set = c.base;
            set[c.key] = c.from;
            Rig r(sr, 1, set);
            const size_t at = sr / 2 + off * 41;
            Sig head(x.begin(), x.begin() + at), tail(x.begin() + at, x.end());
            Sig y = r.run({head})[0];
            r.set(c.key, c.to);
            const Sig y2 = r.run({tail})[0];
            y.insert(y.end(), y2.begin(), y2.end());
            worst = std::max(worst, click_db(y, at - 8, sr / 8, sr));
            // 切り替えの途中で音が消えないか（5ms ごとの音量の最小）
            auto level = [&](size_t s) { return max_abs(y, s, s + sr / 100); };
            const double ref = std::min(level(at - sr / 20), level(at + sr / 4));
            for (size_t s = at - sr / 100; s < at + sr / 8; s += sr / 200)
                quiet = std::min(quiet, db(level(s) / ref));
        }
        char msg[200];
        std::snprintf(msg, sizeof msg, "%s: %%.1f dB、いちばん静かな所 %%.1f dB", c.name);
        check(worst < 6 && quiet > -9, msg, worst, quiet);
    }
}

void test_onesided() {
    std::printf("\n■ 片側だけの声が終わって左右とも無音になったとき、声の最後が切れないか\n");
    const int sr = 48000;
    Sig x = vowel(sr, 0.8, 150);
    x.resize(sr * 3 / 2, 0.0f);
    const Sig zero(x.size(), 0.0f);
    const std::map<std::string, double> set = {{"pakitto", 0}, {"pitch", 4}};
    const Sig ref = Rig(sr, 1, set).run({x})[0];
    const size_t end = (size_t)(0.8 * sr);
    const Multi y = Rig(sr, 2, set).run({zero, x});
    check(error_db(y[1], ref, end, end + sr / 20) < -40, "右だけの声: 最後の 32ms のずれ %.1f dB",
          error_db(y[1], ref, end, end + sr / 20));
    check(max_abs(y[0], 0, y[0].size()) < 1e-6, "左は無音のまま（最大 %.2g）", max_abs(y[0], 0, y[0].size()));
}

// 左右の相関（±1ms のうち最大）と、そのときのずれ
void inter_channel(const Sig &a, const Sig &b, int sr, size_t from, size_t to, double &corr, double &lag) {
    corr = -2;
    lag = 0;
    const int m = sr / 1000;
    for (int d = -m; d <= m; ++d) {
        double s = 0, e0 = 1e-20, e1 = 1e-20;
        for (size_t i = from; i < to; ++i) {
            s += (double)a[i] * b[i + d];
            e0 += (double)a[i] * a[i];
            e1 += (double)b[i + d] * b[i + d];
        }
        if (s / std::sqrt(e0 * e1) > corr) {
            corr = s / std::sqrt(e0 * e1);
            lag = d;
        }
    }
}

void test_stereo() {
    std::printf("\n■ ステレオの声：左右のそろい方（位相）が処理後も保たれるか\n");
    const struct {
        int sr;
        double f0;
    } cases[] = {{48000, 110}, {48000, 160}, {48000, 230}, {44100, 160}, {96000, 160}};
    for (auto [sr, f0] : cases) {
        for (float st : {4.0f, -4.0f}) {
            double worst = 1, worst_lag = 0, in_corr = 0, lag = 0;
            for (int seed = 0; seed < 4; ++seed) {
                std::mt19937 rng(seed);
                std::normal_distribution<float> nd(0, 0.002f);
                // 0.35 秒の声と 0.15 秒の間を 4 回。右は小さく、12 サンプル（約 8cm ぶん）遅れて届く
                Sig v = vowel(sr, 2.0, f0, 40), l(v.size()), r(v.size());
                for (size_t i = 0; i < v.size(); ++i) {
                    const double t = std::fmod((double)i / sr, 0.5);
                    v[i] *= (float)std::clamp(std::min(t, 0.35 - t) / 0.02, 0.0, 1.0);
                }
                for (size_t i = 0; i < v.size(); ++i) {
                    l[i] = v[i] + nd(rng);
                    r[i] = 0.5f * (i >= 12 ? v[i - 12] : 0.0f) + nd(rng);
                }
                const Multi y = Rig(sr, 2, {{"pakitto", 0}, {"pitch", st}, {"formant", st / 2}}).run({l, r});
                for (int k = 0; k < 4; ++k) {
                    const size_t s = (size_t)((k * 0.5 + 0.06 + 0.032) * sr), e = s + (size_t)(0.25 * sr);
                    double c, d;
                    inter_channel(y[0], y[1], sr, s, e, c, d);
                    worst = std::min(worst, c);
                    worst_lag = std::max(worst_lag, std::fabs(d - 12));
                    inter_channel(l, r, sr, s, e, in_corr, lag);
                }
            }
            char msg[200];
            std::snprintf(msg, sizeof msg, "%d Hz、%.0fHz の声 %+.0f 半音: 左右の相関の最小 %%.3f（入力 %%.3f）、時間差のずれ 最大 %%.0f サンプル", sr, f0, st);
            check(worst > in_corr - 0.02 && worst_lag <= 4, msg, worst, in_corr, worst_lag);
        }
    }
}

void test_two_voices() {
    std::printf("\n■ 左右で別の人が話しているとき、それぞれの高さで処理されるか\n");
    const int sr = 48000;
    const Sig a = vowel(sr, 1.5, 120), b = vowel(sr, 1.5, 205);
    const Multi y = Rig(sr, 2, {{"pakitto", 0}, {"pitch", 4}}).run({a, b});
    const double k = std::pow(2.0, 4 / 12.0);
    const double ca = cents(f0_of(y[0], sr, sr, 80, 400), 120 * k), cb = cents(f0_of(y[1], sr, sr, 80, 400), 205 * k);
    check(ca < 10 && cb < 10, "左 120Hz / 右 205Hz: ずれ %.1f / %.1f セント", ca, cb);
    // 相手の声が -14dB で回り込んでいても
    Sig l(a.size()), r(a.size());
    for (size_t i = 0; i < a.size(); ++i) {
        l[i] = a[i] + 0.2f * b[i];
        r[i] = b[i] + 0.2f * a[i];
    }
    const Multi z = Rig(sr, 2, {{"pakitto", 0}, {"pitch", 4}}).run({l, r});
    const double da = cents(f0_of(z[0], sr, sr, 80, 400), 120 * k), dc = cents(f0_of(z[1], sr, sr, 80, 400), 205 * k);
    check(da < 25 && dc < 25, "回り込みあり: ずれ %.1f / %.1f セント", da, dc);
    // かわるがわる話す（0.4 秒ずつ）
    Sig u = a, v = b;
    for (size_t i = 0; i < u.size(); ++i)
        (i / (sr * 2 / 5) % 2 ? u : v)[i] = 0.0f;
    const Multi w = Rig(sr, 2, {{"pakitto", 0}, {"pitch", 4}}).run({u, v});
    const double ea = cents(f0_of(w[0], sr, (size_t)(0.95 * sr), 80, 400), 120 * k),
                 eb = cents(f0_of(w[1], sr, (size_t)(0.55 * sr), 80, 400), 205 * k);
    check(ea < 10 && eb < 10, "かわるがわる: ずれ %.1f / %.1f セント", ea, eb);
}

void test_formats() {
    std::printf("\n■ サンプルレート・チャンネル数・ブロックの長さを変えても同じ結果か\n");
    for (int sr : {44100, 48000, 96000}) {
        const Sig x = vowel(sr, 1.2, 140, 30);
        const std::map<std::string, double> set = {{"pitch", 5}, {"formant", 2}};
        const Sig ref = Rig(sr, 1, set).run({x}, sr / 100)[0];
        double worst = -999;
        for (int block : {1, 64, 441, 1024, 4096, 48000})
            worst = std::max(worst, error_db(Rig(sr, 1, set).run({x}, block)[0], ref, 0, x.size()));
        for (size_t ch : {2, 6, 8}) {
            const Multi y = Rig(sr, ch, set).run(Multi(ch, x), 512);
            for (auto &s : y)
                worst = std::max(worst, error_db(s, ref, 0, x.size()));
        }
        Rig flat(sr, 1, {{"pakitto", 0}});
        const Sig y = flat.run({x})[0];
        Sig d(x.size(), 0.0f);
        double best = 0;
        int lat = 0;
        for (int l = (int)(0.031 * sr); l < (int)(0.033 * sr); ++l) {
            for (size_t i = l; i < x.size(); ++i)
                d[i] = x[i - l];
            const double e = error_db(y, d, sr / 5, x.size());
            if (e < best) {
                best = e;
                lat = l;
            }
        }
        char msg[200];
        std::snprintf(msg, sizeof msg, "%d Hz: ブロック・チャンネルによる差 %%.0f dB、0 半音での誤差 %%.0f dB、遅延 %%.2f ms", sr);
        check(worst < -120 && best < -60, msg, worst, best, lat * 1000.0 / sr);
    }
}

void test_bounds() {
    std::printf("\n■ 範囲外の設定（obs-websocket などから入りうる）でも、出力がおかしくならないか\n");
    const int sr = 48000;
    const Sig x = vowel(sr, 0.6, 150);
    struct {
        const char *key;
        double v;
    } cases[] = {{"gain", 1000}, {"gain", 1e9}, {"pitch", 1e6}, {"pitch", -1e6}, {"formant", 1e6}, {"formant", -1e6}, {"mix", 1e6}, {"quality", 99}};
    for (auto &c : cases) {
        const Sig y = Rig(sr, 1, {{"pakitto", 0}, {c.key, c.v}}).run({x})[0];
        const double p = max_abs(y, 0, y.size());
        char msg[120];
        std::snprintf(msg, sizeof msg, "%s = %g: 出力の最大 %%.3g", c.key, c.v);
        check(p > 0.01 && p < 0.3 * 16 * 1.5, msg, p);
    }
}

void test_timestamps() {
    std::printf("\n■ 音声の時刻が少し揺れても音が途切れないか・長い中断のあとは前の音が残らないか\n");
    const int sr = 48000;
    const Sig x = vowel(sr, 1.0, 150);
    const std::map<std::string, double> set = {{"pakitto", 0}, {"pitch", 4}};
    const Sig ref = Rig(sr, 1, set).run({x})[0];
    Rig a(sr, 1, set);
    const Sig y = a.run({x}, 480, [&](size_t i) {
        if (i == 24000)
            a.ts -= 11000000; // 11ms だけ戻る
    })[0];
    check(error_db(y, ref, 0, x.size()) < -60, "時刻が 11ms 戻る: 元との差 %.1f dB", error_db(y, ref, 0, x.size()));
    Rig b(sr, 1, set);
    b.run({x});
    b.ts += 2000000000ULL;
    const Sig z = b.run({Sig(sr / 5, 0.0f)})[0];
    check(max_abs(z, 0, z.size()) < 1e-6, "2 秒の中断のあと: 残りの最大 %.2g", max_abs(z, 0, z.size()));
    // 1 秒ぶんの長いブロックは中断ではない
    Rig c(sr, 1, set);
    const Sig w = c.run({x}, sr / 5 * 3)[0];
    check(error_db(w, ref, 0, x.size()) < -60, "0.6 秒の長いブロック: 元との差 %.1f dB", error_db(w, ref, 0, x.size()));
}

void test_silence_speed() {
    std::printf("\n■ 声のあとの無音で重くならないか（非正規化数）\n");
    const int sr = 48000;
    Sig x = vowel(sr, 1.0, 150);
    auto cost = [&](Rig &r, const Sig &s) {
        double best = 1e9;
        for (int k = 0; k < 3; ++k) {
            const auto t0 = std::chrono::steady_clock::now();
            r.run({s});
            best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        }
        return best / ((double)s.size() / sr) * 100;
    };
    Sig tiny(sr * 5);
    for (size_t i = 0; i < tiny.size(); ++i)
        tiny[i] = 1e-39f * (float)((i * 7919) % 13);
    for (int pk = 0; pk < 2; ++pk) {
        Rig r(sr, 1, {{"pakitto", (double)pk}, {"pitch", 4}});
        const double v = cost(r, x);
        r.run({x});
        const double z = cost(r, Sig(sr * 5, 0.0f)), d = cost(r, tiny);
        check(z < v * 1.5 + 0.2 && d < v * 1.5 + 0.2, "CPU 1 コアの 声 %.2f%% / 無音 %.2f%% / 極小値 %.2f%%", v, z, d);
    }
}

void test_onset_click() {
    std::printf("\n■ 低い声の出だしでプツッと言わないか（続いている声と比べた 4 階差分の最大、dB）\n");
    const int sr = 48000;
    for (double f0 : {80.0, 95.0, 120.0, 200.0}) {
        for (float st : {-4.0f, 0.0f, 4.0f}) {
            double worst = -99;
            for (int k = 0; k < 16; ++k) {
                const Sig v = vowel(sr, 1.2, f0);
                Sig x(v.size(), 0.0f);
                const size_t on = sr / 2 + k * 53;
                for (size_t i = on; i < x.size(); ++i)
                    x[i] = v[i] * (float)std::min(1.0, 0.5 - 0.5 * std::cos(kPi * std::min(1.0, (i - on) / (0.015 * sr))));
                const Sig y = Rig(sr, 1, {{"pakitto", 0}, {"pitch", st}, {"formant", st / 2}}).run({x})[0];
                worst = std::max(worst, click_db(y, on, sr / 8, sr));
            }
            check(worst < 6, "%.0fHz %+.0f 半音: %.1f dB", f0, st, worst);
        }
    }
}

void test_threads() {
    std::printf("\n■ 別のスレッドから設定を変え続けても、音が壊れないか\n");
    const int sr = 48000;
    const Sig a = vowel(sr, 3.0, 120, 40), b = vowel(sr, 3.0, 180, 40);
    Rig r(sr, 2, {{"pitch", 4}});
    std::atomic<bool> stop{false};
    int updates = 0;
    std::thread t([&] {
        const char *keys[] = {"quality", "pitch", "formant", "gain", "mix", "pakitto"};
        std::mt19937 rng(5);
        while (!stop) {
            const int k = (int)(rng() % 6), v = (int)(rng() % 101);
            r.set(keys[k], k == 0 ? v % 3 : k == 4 ? v : k == 5 ? v % 2 : v % 13 - 6);
            ++updates;
        }
    });
    double peak = 0;
    for (int k = 0; k < 10; ++k) {
        const Multi y = r.run({a, b});
        peak = std::max({peak, max_abs(y[0], 0, a.size()), max_abs(y[1], 0, a.size())});
    }
    stop = true;
    t.join();
    check(peak > 0.01 && peak < 2 && r.allocs == 0, "設定の変更 %.0f 回: 出力の最大 %.2f、音声側の確保 %.0f 回", updates, peak, r.allocs);
}

void test_speed() {
    std::printf("\n■ 全体の重さ（48kHz、ぱきっと入り）\n");
    const int sr = 48000;
    const Sig a = vowel(sr, 20.0, 130), b = vowel(sr, 20.0, 190);
    const struct {
        const char *name;
        Multi in;
    } cases[] = {{"モノラル", {a}}, {"左右同じ声", {a, a}}, {"左右別の声", {a, b}}};
    for (auto &c : cases) {
        double best = 1e9;
        for (int k = 0; k < 3; ++k) {
            Rig r(sr, c.in.size(), {{"pitch", 4}, {"formant", 2}});
            const auto t0 = std::chrono::steady_clock::now();
            r.run(c.in);
            best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        }
        char msg[120];
        std::snprintf(msg, sizeof msg, "%s: CPU 1 コアの %%.2f%%%%", c.name);
        check(best / 20 < 0.1, msg, best / 20 * 100);
    }
}

void test_detector() {
    std::printf("\n■ 高さの検出：1 オクターブの取り違いなどがないか（声が続いている間の割合）\n");
    for (int sr : {44100, 48000, 96000}) {
        int bad = 0, total = 0, unvoiced = 0;
        double sum = 0;
        for (double f0 : {75.0, 90.0, 110.0, 150.0, 210.0, 300.0, 420.0, 600.0, 800.0})
            for (int pk = 0; pk < 2; ++pk)
                for (double noise : {0.0, 0.01, 0.03}) {
                    Sig x = vowel(sr, 0.6, f0, 30);
                    std::mt19937 rng(3);
                    std::normal_distribution<float> nd(0, (float)noise);
                    pf::PsolaShifter p;
                    p.init(sr);
                    pf::ThreeBandEq eq;
                    eq.init(sr);
                    for (size_t i = 0; i < x.size(); ++i) {
                        float v = x[i] + (noise > 0 ? nd(rng) : 0.0f), o;
                        if (pk)
                            v = eq.process(v, 1, 0, 1);
                        p.process(&v, &o, 1);
                        if (i < x.size() / 4 || i % 200)
                            continue;
                        ++total;
                        if (!p.voiced()) {
                            ++unvoiced;
                            continue;
                        }
                        const double c = cents(sr / p.period(), f0);
                        if (c > 100)
                            ++bad;
                        else
                            sum += c;
                    }
                }
        char msg[200];
        std::snprintf(msg, sizeof msg, "%d Hz: 取り違い %%.2f%%%%、無声と誤判定 %%.2f%%%%、平均のずれ %%.0f セント（ビブラート込み）", sr);
        check(bad * 200 < total && unvoiced * 50 < total, msg, 100.0 * bad / total, 100.0 * unvoiced / total,
              sum / std::max(1, total - bad - unvoiced));
    }
}

} // namespace

int main(int argc, char **argv) {
    const struct {
        const char *name;
        void (*fn)();
    } tests[] = {{"nan", test_nan},           {"alloc", test_alloc},         {"click", test_click},
                 {"onesided", test_onesided}, {"stereo", test_stereo},       {"voices", test_two_voices},
                 {"formats", test_formats},   {"bounds", test_bounds},       {"timestamps", test_timestamps},
                 {"silence", test_silence_speed}, {"onset", test_onset_click}, {"detector", test_detector},
                 {"threads", test_threads},   {"speed", test_speed}};
    bool found = argc < 2;
    for (auto &t : tests)
        if (argc < 2 || !std::strcmp(argv[1], t.name)) {
            t.fn();
            found = true;
        }
    if (!found) {
        std::fprintf(stderr, "テスト名が違います: %s\n", argv[1]);
        return 2;
    }
    std::printf("\n%s（失敗 %d 件）\n", g_fail ? "失敗あり" : "すべて合格", g_fail);
    return g_fail ? 1 : 0;
}
