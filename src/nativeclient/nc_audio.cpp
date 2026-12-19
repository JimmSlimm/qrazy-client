#define _USE_MATH_DEFINES
#include <chrono>
#include "nc_audio.h"
#include "nc_weapon_audio.gen.h"
#include "qrazy_core_api.h"
#include "nc_vk.h"   // logf
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>
#if defined(NC_WINDOWS)
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlwapi.h>
#include <wrl/client.h>
#else
#include <mpg123.h>
#include <SDL3/SDL.h>   // Linux: SDL3 audio streams (PipeWire / PulseAudio / ALSA underneath)
#endif

extern "C" int stb_vorbis_decode_memory(const unsigned char* mem, int len, int* channels, int* sample_rate, short** output);   // stb_vorbis.c (public domain); output is malloc'ed

namespace nc {

namespace {
struct Sound { std::vector<float> data; int channels = 1; };   // interleaved float at the device rate; 1 or 2 channels
constexpr char grappleFire[] = "weapons/grapple/grapfire";
constexpr char grapplePull[] = "weapons/grapple/grappull";
constexpr char webFire[] = "qrazy/grapple/webshot";
constexpr char webPull[] = "qrazy/grapple/webpull";
struct Voice { int id; int emitter = 0; std::shared_ptr<const Sound> snd; size_t pos = 0; bool positional; double at[3]; double gain; bool loop, ui, funny, hookPull; size_t limit; SoundGroup group; };

// ---- decoding
bool decodeWav(const std::vector<uint8_t>& b, std::vector<float>& out, int& ch, int& rate) {
  if (b.size() < 12 || memcmp(b.data(), "RIFF", 4) || memcmp(b.data() + 8, "WAVE", 4)) return false;
  int fmtTag = 0, bits = 0; ch = 0; rate = 0; size_t at = 12; const uint8_t* data = nullptr; size_t dataLen = 0;
  while (at + 8 <= b.size()) {
    uint32_t len; memcpy(&len, &b[at + 4], 4); const uint8_t* body = &b[at + 8]; const size_t avail = std::min<size_t>(len, b.size() - at - 8);
    if (!memcmp(&b[at], "fmt ", 4) && avail >= 16) { uint16_t t, c, bp; uint32_t r; memcpy(&t, body, 2); memcpy(&c, body + 2, 2); memcpy(&r, body + 4, 4); memcpy(&bp, body + 14, 2); fmtTag = t; ch = c; rate = (int)r; bits = bp;
      if (t == 0xFFFE && avail >= 26) { uint16_t sub; memcpy(&sub, body + 24, 2); fmtTag = sub; } }
    else if (!memcmp(&b[at], "data", 4)) { data = body; dataLen = avail; }
    at += 8 + (size_t)len + (len & 1);
  }
  if (!data || ch < 1 || rate < 1000 || !((fmtTag == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) || (fmtTag == 3 && bits == 32))) return false;
  const size_t bytes = (size_t)bits / 8, frames = dataLen / (bytes * (size_t)ch); out.resize(frames * (size_t)ch);
  for (size_t i = 0; i < frames * (size_t)ch; ++i) {
    const uint8_t* p = data + i * bytes; float v;
    if (fmtTag == 3) memcpy(&v, p, 4); else if (bits == 8) v = ((int)p[0] - 128) / 128.f; else if (bits == 16) { int16_t s; memcpy(&s, p, 2); v = s / 32768.f; }
    else if (bits == 24) { int32_t s = (int32_t)((p[0] << 8) | (p[1] << 16) | ((uint32_t)p[2] << 24)); v = (float)(s >> 8) / 8388608.f; } else { int32_t s; memcpy(&s, p, 4); v = (float)((double)s / 2147483648.0); }
    out[i] = v;
  }
  return true;
}
bool decodeOgg(const std::vector<uint8_t>& b, std::vector<float>& out, int& ch, int& rate) {
  short* pcm = nullptr; const int frames = stb_vorbis_decode_memory(b.data(), (int)b.size(), &ch, &rate, &pcm); if (frames <= 0 || !pcm) return false;
  out.resize((size_t)frames * (size_t)ch); for (size_t i = 0; i < out.size(); ++i) out[i] = pcm[i] / 32768.f; free(pcm); return ch >= 1 && ch <= 8;
}
static void appendPcm16(std::vector<float>& pcm, const void* data, size_t bytes) {
  const auto* raw = static_cast<const uint8_t*>(data);
  const size_t offset = pcm.size();
  pcm.resize(offset + bytes / 2);
  for (size_t i = 0; i < bytes / 2; ++i) {
    int16_t sample;
    memcpy(&sample, raw + i * 2, sizeof sample);
    pcm[offset + i] = sample / 32768.f;
  }
}

static bool decodeMp3(const std::vector<uint8_t>& bytes, std::vector<float>& pcm, int& ch, int& rate) {
  pcm.clear();
#if defined(NC_WINDOWS)
  using Microsoft::WRL::ComPtr;
  if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false;
  struct Shutdown { ~Shutdown() { MFShutdown(); } } shutdown;
  ComPtr<IStream> memory;
  memory.Attach(SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size())));
  ComPtr<IMFByteStream> stream;
  ComPtr<IMFSourceReader> reader;
  ComPtr<IMFMediaType> format;
  ComPtr<IMFAttributes> attributes;
  const DWORD audio = MF_SOURCE_READER_FIRST_AUDIO_STREAM;
  if (!memory || FAILED(MFCreateMFByteStreamOnStream(memory.Get(), &stream)) ||
      FAILED(stream.As(&attributes)) || FAILED(attributes->SetString(MF_BYTESTREAM_CONTENT_TYPE, L"audio/mpeg")) ||
      FAILED(MFCreateSourceReaderFromByteStream(stream.Get(), nullptr, &reader)) ||
      FAILED(MFCreateMediaType(&format)) || FAILED(format->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio)) ||
      FAILED(format->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM)) ||
      FAILED(format->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16)) ||
      FAILED(reader->SetCurrentMediaType(audio, nullptr, format.Get()))) return false;
  format.Reset();
  UINT32 channels = 0, hz = 0, bits = 0;
  if (FAILED(reader->GetCurrentMediaType(audio, &format)) ||
      FAILED(format->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels)) ||
      FAILED(format->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &hz)) ||
      FAILED(format->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits)) ||
      channels < 1 || channels > 2 || hz == 0 || bits != 16) return false;
  ch = int(channels);
  rate = int(hz);
  for (;;) {
    ComPtr<IMFSample> sample;
    DWORD flags = 0;
    if (FAILED(reader->ReadSample(audio, 0, nullptr, &flags, nullptr, &sample)) ||
        (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))) return false;
    if (sample) {
      ComPtr<IMFMediaBuffer> buffer;
      BYTE* data = nullptr;
      DWORD length = 0;
      if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) ||
          FAILED(buffer->Lock(&data, nullptr, &length))) return false;
      appendPcm16(pcm, data, length);
      buffer->Unlock();
    }
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
  }
#else
  static const bool initialized = mpg123_init() == MPG123_OK;
  if (!initialized) return false;
  std::unique_ptr<mpg123_handle, decltype(&mpg123_delete)> decoder(mpg123_new(nullptr, nullptr), mpg123_delete);
  if (!decoder || mpg123_open_feed(decoder.get()) != MPG123_OK ||
      mpg123_feed(decoder.get(), bytes.data(), bytes.size()) != MPG123_OK) return false;
  long hz = 0;
  int encoding = 0;
  if (mpg123_getformat(decoder.get(), &hz, &ch, &encoding) != MPG123_OK ||
      hz <= 0 || ch < 1 || ch > 2 || encoding != MPG123_ENC_SIGNED_16) return false;
  rate = int(hz);
  unsigned char output[16384];
  for (;;) {
    size_t read = 0;
    const int result = mpg123_read(decoder.get(), output, sizeof output, &read);
    appendPcm16(pcm, output, read);
    if (result == MPG123_DONE || result == MPG123_NEED_MORE) break;
    if (result != MPG123_OK) return false;
  }
#endif
  return !pcm.empty();
}

std::shared_ptr<Sound> makeSound(std::vector<float>& src, int ch, int rate, int devRate) {
  auto s = std::make_shared<Sound>(); const int outCh = ch >= 2 ? 2 : 1; const size_t frames = src.size() / (size_t)ch;
  std::vector<float> flat(frames * (size_t)outCh);   // 1 channel stays mono, 2+ keep the first two
  for (size_t f = 0; f < frames; ++f) for (int c = 0; c < outCh; ++c) flat[f * (size_t)outCh + (size_t)c] = src[f * (size_t)ch + (size_t)c];
  if (rate == devRate) { s->data.swap(flat); s->channels = outCh; return s; }
  const double ratio = (double)rate / devRate; const size_t outFrames = (size_t)((double)frames / ratio); s->data.resize(outFrames * (size_t)outCh); s->channels = outCh;   // linear resampling at load time
  for (size_t f = 0; f < outFrames; ++f) { const double p = (double)f * ratio; const size_t i0 = (size_t)p, i1 = std::min(i0 + 1, frames - 1); const float t = (float)(p - (double)i0);
    for (int c = 0; c < outCh; ++c) s->data[f * (size_t)outCh + (size_t)c] = flat[i0 * (size_t)outCh + (size_t)c] * (1 - t) + flat[i1 * (size_t)outCh + (size_t)c] * t; }
  return s;
}
// Port of hook-audio.js hookHitSamples: a damped knock with a brief higher contact sound, 150 ms mono.
static std::shared_ptr<Sound> hookHitSound(int rate) {
  auto sound = std::make_shared<Sound>();
  const size_t n = size_t(std::lround(rate * 0.15));
  sound->data.resize(n);
  const double tau = 6.283185307179586;
  for (size_t i = 0; i < n; ++i) {
    const double t = double(i) / rate;
    const double fade = std::min({1.0, t / 0.002, double(n - 1 - i) / (0.012 * rate)});
    sound->data[i] = float(fade * (0.46 * std::exp(-26 * t) * std::sin(tau * 320 * t)
                                 + 0.22 * std::exp(-38 * t) * std::sin(tau * 870 * t)
                                 + 0.11 * std::exp(-65 * t) * std::sin(tau * 1730 * t)));
  }
  return sound;
}

// ---- the game's synthesized cues (audio.js SYNTH_NOTES / SYNTH_STYLE): each note is a set of oscillators with a linear attack and an exponential fade to 0.001, summed into one mono buffer
static std::shared_ptr<Sound> synthSound(const std::string& kind, int rate) {
  const int count = qc_sound_synth(kind.data(), int(kind.size()), nullptr, 0);
  if (count <= 0) return nullptr;
  std::vector<double> recipe(size_t(count) * 7);
  if (qc_sound_synth(kind.data(), int(kind.size()), recipe.data(), count) != count) return nullptr;
  double end = 0;
  constexpr double startDelay = .005;
  for (int row = 0; row < count; ++row) end = std::max(end, startDelay + recipe[row * 7 + 2] + recipe[row * 7 + 3] + .02);
  auto sound = std::make_shared<Sound>();
  sound->data.assign(size_t(end * rate) + 1, 0.f);
  for (int row = 0; row < count; ++row) {
    const double* r = recipe.data() + row * 7;
    const double hz = r[1], at = startDelay + r[2], duration = r[3], glide = r[4], peak = r[5], attack = r[6];
    double phase = 0;
    for (size_t i = size_t(std::ceil(at * rate)); i < sound->data.size() && i < (at + duration + .02) * rate; ++i) {
      const double age = double(i) / rate - at;
      const double u = std::min(1.0, age / duration);
      const double frequency = glide > 0 ? hz * std::pow(glide / hz, u) : hz;
      const double env = age < attack ? age / attack * peak
        : age < duration ? peak * std::pow(.001 / peak, (age - attack) / (duration - attack)) : .001;
      const double sine = std::sin(phase);
      const double wave = r[0] == 0 ? sine : r[0] == 1 ? 2 / M_PI * std::asin(sine) : (sine >= 0 ? 1.0 : -1.0);
      sound->data[i] += float(wave * env);
      phase += 2 * M_PI * frequency / rate;
    }
  }
  return sound;
}

static bool isFunny(const std::string& name) { return name.compare(0, 6, "funny/") == 0 || name.compare(0, 14, "funny-special/") == 0; }

// Reads, decodes and resamples one sound from the archives. nullptr = not found or undecodable.
static std::shared_ptr<Sound> decodeSound(const FileSource* files, int mapArchive, const std::string& name, int rate) {
  std::shared_ptr<Sound> sound;
  std::vector<uint8_t> bytes;
  std::vector<float> pcm;
  int ch = 0, sr = 0;
  const auto decode = [&](const std::string& path, bool mapOnly = false) {
    const auto read = [&](const char* ext) {
      const std::string entry = "sound/" + path + ext;
      return mapOnly ? files->readFrom(mapArchive, entry, bytes) : files->read(entry, bytes);
    };
    return files && ((read(".wav") && decodeWav(bytes, pcm, ch, sr)) ||
      (read(".ogg") && decodeOgg(bytes, pcm, ch, sr)) ||
      (!mapOnly && read(".mp3") && decodeMp3(bytes, pcm, ch, sr)));
  };
  const bool special = name.compare(0, 14, "funny-special/") == 0;
  const bool funny = name.compare(0, 6, "funny/") == 0;
  const bool mapSound = mapArchive >= 0 && !special && !funny;
  bool found = (mapSound && decode(name, true)) || decode(name);
  if (!found && name.compare(0, 6, "funny/") == 0) {
    const auto clip = name.substr(special ? 14 : 6);
    if (files) for (const std::string& path : files->funnyClips(clip)) if ((found = decode(path))) break;
  }
  if (found) sound = makeSound(pcm, ch, sr, rate);
  return sound;
}

}  // namespace

struct Audio::Impl {
  const FileSource* files = nullptr; std::string voiceName = "sarge"; std::mutex mu; std::vector<Voice> voices; std::map<std::string, std::shared_ptr<Sound>> cache; int nextId = 1;
  int mapArchive = -1;
  bool webHook = false;
  std::minstd_rand loopPhase{1};
  double listenerPos[3] = {0, 0, 0}; double rightX = -1, rightZ = 0; bool worldMuted = false; float master = 0.5f, footstep = 1.f, ambient = 1.f; std::atomic<bool> muted{false};
#if defined(NC_WINDOWS)
  IAudioClient* client = nullptr; IAudioRenderClient* render = nullptr; HANDLE event = nullptr; std::thread thread;
  void loop();
#else
  SDL_AudioStream* stream = nullptr;
#endif
  std::atomic<bool> run{false};
  int rate = 48000, channels = 2; uint32_t bufferFrames = 0; AudioStats st; std::atomic<uint64_t> underruns{0}, played{0}, missing{0};

  void cacheBrowserAudio() {
    for (const auto& asset : weapon_audio::assets) {
      std::vector<float> pcm(asset.begin, asset.end);
      cache[asset.cue] = makeSound(pcm, 1, asset.rate, rate);
    }
    cache["weapons/grapple/graphit"] = hookHitSound(rate);   // chain and web hooks, spectators included
  }

  std::shared_ptr<Sound> load(const std::string& name) {
    auto it = cache.find(name); if (it != cache.end()) return it->second;
    if (name.compare(0, 6, "synth:") == 0) return cache[name] = synthSound(name.substr(6), rate);
    auto sound = decodeSound(files, mapArchive, name, rate);
    if (!sound) noteMissing(name);
    return cache[name] = sound;
  }
  void noteMissing(const std::string& name) {
    if (++missing <= 12) logf("sound not found or undecodable: %s", name.c_str());
  }

  std::string cueName;

  // Funny clips are long: their first play is decoded on a worker thread so the game loop never waits for it.
  struct FunnyJob { FileSource files; std::string name; double gain; SoundGroup group; int flags; double limit; uint64_t epoch; };
  std::thread decoder;
  std::condition_variable jobReady;
  std::deque<FunnyJob> jobs;                                    // guarded by mu, like the three below
  std::map<std::string, std::shared_ptr<Sound>> funnyCache;
  uint64_t funnyEpoch = 0;                                      // bumped when funny clips are stopped: an older request then never starts
  bool decoderQuit = false;
  void decodeLoop();
  void stopDecoder() {
    { std::lock_guard<std::mutex> g(mu); decoderQuit = true; jobs.clear(); }
    jobReady.notify_all();
    if (decoder.joinable()) decoder.join();
  }
  void mix(float* out, uint32_t frames) {
    memset(out, 0, (size_t)frames * (size_t)channels * sizeof(float)); const bool focusMuted = muted.load();
    std::lock_guard<std::mutex> g(mu);
    for (size_t vi = 0; vi < voices.size();) {
      Voice& v = voices[vi];
      if (worldMuted && !v.ui && !v.loop) { ++vi; continue; }
      const Sound& s = *v.snd; const size_t total = v.limit; float gl = 1, gr = 1; double gain = v.gain * master;
      if (v.group == SoundGroup::Footstep) gain *= footstep; else if (v.group == SoundGroup::Ambient) gain *= ambient;
      if (v.hookPull && !webHook) gain *= .5;   // the core emits .5; the chain plays at .25
      if (v.positional) {
        double pan = 0;
        gain *= qc_sound_spatial(v.at[0] - listenerPos[0], v.at[1] - listenerPos[1],
          v.at[2] - listenerPos[2], rightX, rightZ, &pan);
        const double a = (pan + 1) * M_PI / 4; gl = (float)std::cos(a); gr = (float)std::sin(a);
      }
      const float gF = (focusMuted || (worldMuted && !v.ui)) ? 0.f : float(gain); uint32_t f = 0;
      for (; f < frames; ++f) {
        if (v.pos >= total) { if (v.loop) v.pos = 0; else break; }
        float l, r; if (s.channels == 1) { l = r = s.data[v.pos]; } else { l = s.data[v.pos * 2]; r = s.data[v.pos * 2 + 1]; }
        if (v.positional) {
          if (s.channels == 1) { l *= gl; r *= gr; }
          else if (gl > gr) { l += r * (gl * gl - gr * gr); r *= 2 * gl * gr; }
          else { r += l * (gr * gr - gl * gl); l *= 2 * gl * gr; }
        }
        const size_t fadeFrames = size_t(rate * .3);
        const float level = v.limit < s.data.size() / size_t(s.channels)
          ? gF * std::min(1.f, float(v.limit - v.pos) / float(fadeFrames)) : gF;
        float* o = out + (size_t)f * (size_t)channels;
        o[0] += l * level;
        if (channels > 1) o[1] += r * level;
        ++v.pos;
      }
      if (v.pos >= total && !v.loop) voices.erase(voices.begin() + (long)vi); else ++vi;
    }
    for (uint32_t i = 0; i < frames * (uint32_t)channels; ++i) {   // soft knee above .8, then a hard stop: many voices must not wrap or slam into a clipped boom
      const float x = out[i], a = std::fabs(x);
      out[i] = a <= .8f ? x : std::copysign(.8f + .2f * std::tanh((a - .8f) / .2f), x);
    }
  }
};

#if defined(NC_WINDOWS)
void Audio::Impl::loop() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED); DWORD task = 0; HANDLE h = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task); (void)h;
  while (run) {
    if (WaitForSingleObject(event, 200) != WAIT_OBJECT_0) continue;
    uint32_t pad = 0; if (FAILED(client->GetCurrentPadding(&pad))) continue; const uint32_t avail = bufferFrames - pad; if (!avail) continue;
    BYTE* buf = nullptr; if (FAILED(render->GetBuffer(avail, &buf))) continue;
    if (pad == 0) ++underruns;   // the engine had nothing queued when we woke: a glitch happened or is about to
    mix((float*)buf, avail); render->ReleaseBuffer(avail, 0);
  }
  CoUninitialize();
}

#endif

Audio::Audio() : m(new Impl()) {}
Audio::~Audio() { shutdown(); delete m; }

#if defined(NC_WINDOWS)
bool Audio::init(const FileSource* files, int mapArchive) {
  Impl& a = *m; a.files = files; a.mapArchive = mapArchive; a.voices.reserve(64); a.cueName.reserve(160); CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  IMMDeviceEnumerator* en = nullptr; if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en))) return false;
  IMMDevice* dev = nullptr; HRESULT hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev); en->Release(); if (FAILED(hr)) { logf("audio: no output device"); return false; }
  hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&a.client); dev->Release(); if (FAILED(hr)) return false;
  WAVEFORMATEX* fmt = nullptr; if (FAILED(a.client->GetMixFormat(&fmt))) return false;
  a.rate = (int)fmt->nSamplesPerSec; a.channels = (int)fmt->nChannels;
  bool isFloat = fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT; if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) { const WAVEFORMATEXTENSIBLE* x = (const WAVEFORMATEXTENSIBLE*)fmt; isFloat = x->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT; }
  if (!isFloat || fmt->wBitsPerSample != 32) { logf("audio: the device mix format is not 32-bit float; not supported yet"); CoTaskMemFree(fmt); return false; }
  a.event = CreateEventW(nullptr, FALSE, FALSE, nullptr); bool low = false; double periodMs = 0;
  IAudioClient3* c3 = nullptr;
  if (SUCCEEDED(a.client->QueryInterface(__uuidof(IAudioClient3), (void**)&c3))) {   // the engine's smallest shared period (typically 2.7 to 10 ms)
    uint32_t defP, fund, minP, maxP; if (SUCCEEDED(c3->GetSharedModeEnginePeriod(fmt, &defP, &fund, &minP, &maxP)) && SUCCEEDED(c3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, minP, fmt, nullptr))) { low = true; periodMs = 1000.0 * minP / a.rate; }
    c3->Release();
  }
  if (!low) {
    REFERENCE_TIME def = 0, minT = 0; a.client->GetDevicePeriod(&def, &minT); periodMs = def / 10000.0;
    if (FAILED(a.client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, def, 0, fmt, nullptr))) { logf("audio: device initialisation failed"); CoTaskMemFree(fmt); return false; }
  }
  CoTaskMemFree(fmt);
  if (FAILED(a.client->SetEventHandle(a.event)) || FAILED(a.client->GetBufferSize(&a.bufferFrames)) || FAILED(a.client->GetService(__uuidof(IAudioRenderClient), (void**)&a.render))) return false;
  a.cacheBrowserAudio();
  { BYTE* buf; if (SUCCEEDED(a.render->GetBuffer(a.bufferFrames, &buf))) { memset(buf, 0, (size_t)a.bufferFrames * (size_t)a.channels * 4); a.render->ReleaseBuffer(a.bufferFrames, 0); } }
  a.run = true; a.thread = std::thread([&a] { a.loop(); }); if (FAILED(a.client->Start())) { a.run = false; a.thread.join(); return false; }
  a.st.rate = a.rate; a.st.channels = a.channels; a.st.periodMs = periodMs; a.st.lowLatency = low;
  logf("audio: %d Hz, %d channels, %s period %.1f ms, buffer %u frames", a.rate, a.channels, low ? "low-latency" : "default", periodMs, a.bufferFrames);
  return true;
}

void Audio::shutdown() {
  Impl& a = *m; a.stopDecoder(); if (a.run) { a.run = false; if (a.event) SetEvent(a.event); if (a.thread.joinable()) a.thread.join(); if (a.client) a.client->Stop(); }
  if (a.render) { a.render->Release(); a.render = nullptr; } if (a.client) { a.client->Release(); a.client = nullptr; } if (a.event) { CloseHandle(a.event); a.event = nullptr; }
  a.voices.clear(); a.cache.clear(); a.funnyCache.clear();
}

#else
static void SDLCALL sdlFeed(void* user, SDL_AudioStream* stream, int additional, int) {
  Audio::Impl& a = *(Audio::Impl*)user; if (additional <= 0) return;
  const uint32_t frames = (uint32_t)additional / (uint32_t)(sizeof(float) * (size_t)a.channels); if (!frames) return;
  static thread_local std::vector<float> buf; buf.resize((size_t)frames * (size_t)a.channels); a.mix(buf.data(), frames);
  SDL_PutAudioStreamData(stream, buf.data(), (int)(buf.size() * sizeof(float)));
}

bool Audio::init(const FileSource* files, int mapArchive) {
  Impl& a = *m; a.files = files; a.mapArchive = mapArchive; a.voices.reserve(64); a.cueName.reserve(160);
  if (!SDL_WasInit(SDL_INIT_AUDIO)) return false;
  SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");   // a small buffer: about 5 ms at 48 kHz (the backend may round it)
  SDL_AudioSpec spec; SDL_zero(spec); spec.format = SDL_AUDIO_F32; spec.channels = 2; spec.freq = 48000;
  a.rate = spec.freq; a.channels = spec.channels;
  a.cacheBrowserAudio();
  a.run = true; a.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, sdlFeed, &a);
  if (!a.stream) { a.run = false; logf("audio: no output device: %s", SDL_GetError()); return false; }
  if (!SDL_ResumeAudioStreamDevice(a.stream)) {
    logf("audio: could not start SDL playback: %s", SDL_GetError());
    shutdown();
    return false;
  }
  SDL_AudioSpec dev; int frames = 0; double periodMs = 0; if (SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, &frames) && dev.freq > 0) periodMs = 1000.0 * frames / dev.freq;
  a.st.rate = a.rate; a.st.channels = a.channels; a.st.periodMs = periodMs; a.st.lowLatency = periodMs > 0 && periodMs < 8;
  logf("audio: SDL stream %d Hz, %d channels, device buffer %d frames (%.1f ms)", a.rate, a.channels, frames, periodMs);
  return true;
}

void Audio::shutdown() {
  Impl& a = *m; a.stopDecoder(); a.run = false; if (a.stream) { SDL_DestroyAudioStream(a.stream); a.stream = nullptr; }
  a.voices.clear(); a.cache.clear(); a.funnyCache.clear();
}

#endif

void Audio::setListener(const double pos[3], double yaw) { std::lock_guard<std::mutex> g(m->mu); for (int k = 0; k < 3; ++k) m->listenerPos[k] = pos[k]; m->rightX = -std::cos(yaw); m->rightZ = std::sin(yaw); }
void Audio::setVolume(float master, float footsteps, float ambient) { std::lock_guard<std::mutex> g(m->mu); m->master = master; m->footstep = footsteps; m->ambient = ambient; }
void Audio::setMuted(bool muted) {
  if (!m->muted.exchange(muted) && muted) {
    std::lock_guard<std::mutex> g(m->mu);
    ++m->funnyEpoch;
    m->voices.erase(std::remove_if(m->voices.begin(), m->voices.end(), [](const Voice& v) { return !v.loop; }), m->voices.end());
  }
}
void Audio::stop(int id) { std::lock_guard<std::mutex> g(m->mu); for (size_t i = 0; i < m->voices.size(); ++i) if (m->voices[i].id == id) { m->voices.erase(m->voices.begin() + (long)i); return; } }

void Audio::discardShots() {
  std::lock_guard<std::mutex> g(m->mu);
  m->voices.erase(std::remove_if(m->voices.begin(), m->voices.end(), [](const Voice& v) { return !v.loop && !v.funny; }), m->voices.end());
}

static int startVoice(Audio::Impl& a, const std::string& name, const double* pos, double gain, bool loop, SoundGroup group, int emitter, int flags = 0, double limit = 0);
int Audio::play(const std::string& name, const double* pos, double gain, bool loop, SoundGroup group) { return startVoice(*m, name, pos, gain, loop, group, 0); }
static int addVoiceLocked(Audio::Impl& a, const std::shared_ptr<Sound>& s, const double* pos, double gain, bool loop, SoundGroup group, int emitter, int flags, double limit, bool hookPull) {
  const bool ui = (flags & QC_CUE_UI) != 0;
  if (std::count_if(a.voices.begin(), a.voices.end(), [&](const Voice& v) {
    return v.snd == s && v.loop == loop && !v.ui;
  }) >= 6 && !ui) return 0;
  if (a.voices.size() >= 64) {
    const auto shot = std::find_if(a.voices.begin(), a.voices.end(), [](const Voice& v) { return !v.loop; });
    if (shot == a.voices.end()) return 0;
    a.voices.erase(shot);
  }
  Voice v; v.emitter = emitter; v.id = a.nextId++; v.snd = s; v.positional = pos != nullptr; if (pos) for (int k = 0; k < 3; ++k) v.at[k] = pos[k]; else v.at[0] = v.at[1] = v.at[2] = 0; v.gain = gain; v.loop = loop; v.group = group;
  v.ui = ui;
  v.funny = (flags & QC_CUE_FUNNY) != 0;
  v.hookPull = hookPull;
  v.limit = s->data.size() / size_t(s->channels);
  if (limit > 0 && limit < double(v.limit) / a.rate) v.limit = size_t(limit * a.rate);
  if (!v.limit) return 0;
  if (loop) v.pos = std::uniform_int_distribution<size_t>(0, v.limit - 1)(a.loopPhase);
  a.voices.push_back(std::move(v)); ++a.played; return a.voices.back().id;
}
static int startVoice(Audio::Impl& a, const std::string& name, const double* pos, double gain, bool loop, SoundGroup group, int emitter, int flags, double limit) {
  const bool ui = (flags & QC_CUE_UI) != 0;
  if (!a.run || (!loop && (a.muted || (a.worldMuted && !ui)))) return 0;
  const bool hookPull = loop && name == grapplePull;
  const char* webSample = hookPull ? webPull : name == grappleFire ? webFire : nullptr;
  if (!loop && !pos && a.files && isFunny(name)) {   // a clip still to be decoded has no voice id yet
    std::lock_guard<std::mutex> g(a.mu);
    const auto have = a.funnyCache.find(name);
    if (have != a.funnyCache.end()) return addVoiceLocked(a, have->second, nullptr, gain, false, group, 0, flags, limit, false);
    a.jobs.push_back({a.files->snapshot(), name, gain, group, flags, limit, a.funnyEpoch});
    if (!a.decoder.joinable()) { a.decoderQuit = false; a.decoder = std::thread([&a] { a.decodeLoop(); }); }
    a.jobReady.notify_one();
    return 0;
  }
  auto s = a.webHook && webSample ? a.load(webSample) : a.load(name); if (!s || s->data.empty()) return 0;
  std::lock_guard<std::mutex> g(a.mu);
  return addVoiceLocked(a, s, pos, gain, loop, group, emitter, flags, limit, hookPull);
}
void Audio::Impl::decodeLoop() {
#if defined(NC_WINDOWS)
  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);   // the MP3 decoder is COM
#endif
  {
    std::unique_lock<std::mutex> lock(mu);
    for (;;) {
      jobReady.wait(lock, [&] { return decoderQuit || !jobs.empty(); });
      if (decoderQuit) break;
      FunnyJob job = std::move(jobs.front());
      jobs.pop_front();
      const auto have = funnyCache.find(job.name);
      std::shared_ptr<Sound> sound = have != funnyCache.end() ? have->second : nullptr;
      if (!sound) {
        lock.unlock();
        const auto t0 = std::chrono::steady_clock::now();
        sound = decodeSound(&job.files, -1, job.name, rate);
        const double decodeMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (decodeMs > 50.0) logf("QRAZY funny decode %s: %.1f ms (worker thread)", job.name.c_str(), decodeMs);
        if (!sound) noteMissing(job.name);
        lock.lock();
        if (sound) funnyCache[job.name] = sound;   // a miss is not cached: the pack can appear later
      }
      const bool ui = (job.flags & QC_CUE_UI) != 0;
      if (sound && !sound->data.empty() && !decoderQuit && job.epoch == funnyEpoch && !muted && !(worldMuted && !ui))
        addVoiceLocked(*this, sound, nullptr, job.gain, false, job.group, 0, job.flags, job.limit, false);
    }
  }
#if defined(NC_WINDOWS)
  if (SUCCEEDED(com)) CoUninitialize();
#endif
}

void Audio::setVoice(const std::string& character) { std::lock_guard<std::mutex> g(m->mu); m->voiceName = character; }

void Audio::forgetMissing() {   // game thread, like load()
  std::lock_guard<std::mutex> g(m->mu);
  for (auto it = m->cache.begin(); it != m->cache.end();) it = it->second ? std::next(it) : m->cache.erase(it);
}

void Audio::setWebHook(bool web) {
  Impl& a = *m;
  std::lock_guard<std::mutex> g(a.mu);
  if (a.webHook == web) return;
  a.webHook = web;
  const auto sample = a.cache.find(web ? webPull : grapplePull);
  if (sample == a.cache.end() || !sample->second) return;
  const auto& sound = sample->second;
  const size_t frames = sound->data.size() / size_t(sound->channels);
  if (!frames) return;
  for (Voice& v : a.voices) {
    if (!v.hookPull) continue;
    // Keep the same emitter, position and relative loop phase.
    v.pos = size_t(double(v.pos % v.limit) / v.limit * frames);
    v.limit = frames;
    v.snd = sound;
  }
}

static bool cueSampleName(Audio::Impl& a, const char* name, int flags) {
  auto& sample = a.cueName;
  sample.clear();
  if (flags & 16) {
    sample = "player/";
    if (!(flags & QC_CUE_EXPLICIT_VOICE)) {
      if (a.voiceName.empty() || a.voiceName == "off") return false;
      sample += a.voiceName;
      sample += '/';
    }
  } else if (flags & 32) sample = "synth:";
  else if (flags & QC_CUE_FUNNY) sample = flags & QC_CUE_SPECIAL ? "funny-special/" : "funny/";
  if (name) sample += name;
  return !sample.empty() && sample.front() != '/' && sample.find("..") == std::string::npos &&
         sample.find('\\') == std::string::npos;
}

void Audio::preloadCue(const QcCue& cue) {
  auto& a = *m;
  if (!a.run || (cue.flags & (4 | 64 | QC_CUE_WORLD_MUTE | QC_CUE_STOP_FUNNY))) return;
  if (!cueSampleName(a, cue.name, cue.flags)) return;
  const auto& name = a.cueName;
  const char* webSample = name == grapplePull ? webPull : name == grappleFire ? webFire : nullptr;
  if (a.webHook && webSample) a.load(webSample);
  else a.load(name);
}

void Audio::cue(const char* nameIn, const double* pos, double gain, int flags, int emitter, SoundGroup group) {
  Impl& a = *m;
  if (flags & QC_CUE_WORLD_MUTE) {
    std::lock_guard<std::mutex> g(a.mu);
    a.worldMuted = gain != 0;
    return;
  }
  if (flags & (QC_CUE_STOP_FUNNY | QC_CUE_WR_CLIP | 64)) {
    std::lock_guard<std::mutex> g(a.mu);
    if (flags & (QC_CUE_STOP_FUNNY | QC_CUE_WR_CLIP)) ++a.funnyEpoch;
    a.voices.erase(std::remove_if(a.voices.begin(), a.voices.end(), [&](const Voice& v) {
      return ((flags & 64) && (v.loop || !v.funny)) || ((flags & (QC_CUE_STOP_FUNNY | QC_CUE_WR_CLIP)) && v.funny);
    }), a.voices.end());
    if (flags & (QC_CUE_STOP_FUNNY | 64)) return;
  }
  const bool stopLoop = (flags & 4) != 0, move = (flags & 8) != 0, start = (flags & 2) != 0 || move;
  if (stopLoop || move || start) {   // loops are keyed by their emitter
    std::lock_guard<std::mutex> g(a.mu); Voice* run = nullptr; for (Voice& v : a.voices) if (v.loop && v.emitter == emitter) { run = &v; break; }
    if (stopLoop) { if (run) a.voices.erase(a.voices.begin() + (run - a.voices.data())); return; }
    if (move && run) {
      if (pos) { run->positional = true; for (int k = 0; k < 3; ++k) run->at[k] = pos[k]; }
      return;
    }
    if (run) return;   // a start for a running emitter is ignored
  }
  if (!cueSampleName(a, nameIn, flags)) return;
  const auto& name = a.cueName;
  startVoice(a, name, (flags & 1) ? pos : nullptr, gain, start, group, start ? emitter : 0,
    flags, (flags & QC_CUE_WR_CLIP) ? pos[0] : 0);
}

AudioStats Audio::stats() const { AudioStats s = m->st; s.underruns = m->underruns; s.played = m->played; s.missing = m->missing; std::lock_guard<std::mutex> g(m->mu); s.voices = (int)m->voices.size(); return s; }

}  // namespace nc
