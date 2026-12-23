#define _USE_MATH_DEFINES
#include <chrono>
#include "nc_audio.h"
#include "core_records.h"
#include "nc_coreload.h"
#include "nc_gpuexec.h"   // logCoreState
#include "nc_json.h"
#include "nc_sound.h"
#include "qrazy_core_api.h"
#include "nc_vk.h"   // logf
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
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
// One playing sound. Its levels, sample and end are set from outside; the device thread only adds it up.
struct Voice {
  int id = 0;
  std::shared_ptr<const Sound> snd;          // null: its sample is still being read (it starts at its beginning then)
  size_t pos = 0, limit = 0, fade = 0;       // frames; fade: how many before `limit` it takes to go silent, 0 = no fade
  float mono[2] = {0, 0}, stereo[4] = {0, 0, 0, 0};   // CrSoundCommand
  bool loop = false, held = false, done = false;      // done: played out; the game thread removes it (the device thread frees nothing)
  uint32_t asset = 0; bool waiting = false;  // the sample it wants, while that is not there
  float phase = 0, seconds = 0, fadeSeconds = 0;
};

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

bool decodeAny(const std::string& path, const std::vector<uint8_t>& bytes, std::vector<float>& pcm, int& ch, int& rate) {   // by its extension
  const std::string ext = path.size() > 4 ? path.substr(path.size() - 4) : "";
  return ext == ".wav" ? decodeWav(bytes, pcm, ch, rate) : ext == ".ogg" ? decodeOgg(bytes, pcm, ch, rate) : ext == ".mp3" && decodeMp3(bytes, pcm, ch, rate);
}
// The first of a sample's candidates that exists and decodes (CrSoundAsset.text). nullptr = none.
std::shared_ptr<Sound> decodeCandidates(const FileSource& files, int mapArchive, const std::string& text, int rate) {
  std::vector<uint8_t> bytes; std::vector<float> pcm; int ch = 0, sr = 0;
  const auto attempt = [&](const std::string& path, bool mapOnly) {
    return (mapOnly ? files.readFrom(mapArchive, path, bytes) : files.read(path, bytes)) && decodeAny(path, bytes, pcm, ch, sr);
  };
  bool found = false; std::string stem; std::vector<std::string> exts;   // a run of "#" lines that differ only in their extension
  const auto numbered = [&] {
    if (!stem.empty()) for (const std::string& name : files.numbered(stem, exts)) { for (const std::string& ext : exts) if ((found = attempt(name + ext, false))) break; if (found) break; }
    stem.clear(); exts.clear();
  };
  for (size_t at = 0; at < text.size() && !found;) {
    size_t end = text.find('\n', at); if (end == std::string::npos) end = text.size();
    const std::string line = text.substr(at, end - at); at = end + 1;
    if (line.size() < 3 || line[1] != ' ') continue;
    const std::string path = line.substr(2);
    if (path.find('#') != std::string::npos) {
      const size_t dot = path.rfind('.'); if (dot == std::string::npos) continue;
      if (path.compare(0, dot, stem) != 0 || stem.size() != dot) { numbered(); if (found) break; stem = path.substr(0, dot); }
      exts.push_back(path.substr(dot)); continue;
    }
    numbered(); if (found) break;
    if (line[0] == 'm') found = mapArchive >= 0 && attempt(path, true);
    else if (line[0] == 'a') found = attempt(path, false);
  }
  if (!found) numbered();
  return found && ch > 0 && !pcm.empty() ? makeSound(pcm, ch, sr, rate) : nullptr;
}

}  // namespace

// The core decides every sound (render-core/NATIVE-CLIENT.md 12.11): each service() says what this client knows and runs the commands that come back. Samples are read on two threads (the second takes only what
// a waiting voice needs), generated ones come from the core at load.
struct Audio::Impl {
  const FileSource* files = nullptr; int mapArchive = -1;
  std::mutex mu; std::vector<Voice> voices;   // mu: shared with the device thread
#if defined(NC_WINDOWS)
  IAudioClient* client = nullptr; IAudioRenderClient* render = nullptr; HANDLE event = nullptr; std::thread thread;
  void loop();
#else
  SDL_AudioStream* stream = nullptr;
#endif
  std::atomic<bool> run{false};
  int rate = 48000, channels = 2; uint32_t bufferFrames = 0; AudioStats st; std::atomic<uint64_t> underruns{0}, played{0}, missing{0};
  float knee = .8f, range = .2f;              // guarded by mu
  void noteMissing(const std::string& name) {
    if (++missing <= 12) logf("sound not found or undecodable: %s", name.c_str());
  }

  // ---- samples
  enum State { NONE, QUEUED, URGENT, DECODING, READY, MISSING };
  struct Asset { State state = NONE; bool late = false; std::string text; std::shared_ptr<const Sound> sound; };
  std::vector<Asset> assets;                  // by the core's id; guarded by mu
  std::shared_ptr<const FileSource> mounts;   // what the readers search; replaced when an archive is added; guarded by mu
  struct Job { uint32_t id; std::string text; };
  std::mutex jobMu; std::condition_variable jobReady; std::deque<Job> early, urgent; bool quit = false;   // guarded by jobMu
  std::thread readers[2];
  std::function<void()> lateSample;

  void attach(Voice& v, const std::shared_ptr<const Sound>& sound) {   // mu held
    const size_t frames = sound->data.size() / size_t(sound->channels);
    if (v.snd && v.limit) v.phase = float(double(v.pos % v.limit) / double(v.limit));   // another sample for a running loop: the same relative place
    v.snd = sound; v.waiting = false; v.limit = frames; v.fade = 0; v.pos = 0;
    if (v.seconds > 0 && v.seconds < double(frames) / rate) { v.limit = size_t(double(v.seconds) * rate); v.fade = size_t(double(v.fadeSeconds) * rate); }
    if (!v.limit) { v.done = true; return; }
    if (v.loop) v.pos = std::min(v.limit - 1, size_t(double(v.phase) * double(v.limit)));
  }
  void deliver(uint32_t id, std::shared_ptr<const Sound> sound, const FileSource* searched = nullptr) {   // searched: the mounts it was looked for in
    std::string wanted; bool again = false, now = false;
    {
      std::lock_guard<std::mutex> g(mu);
      Asset& a = assets[id];
      again = !sound && a.state == DECODING && searched && searched != mounts.get();   // an archive came while it was read: look there too
      if (again) a.state = NONE;
      else if (a.state != READY) { a.state = sound ? READY : MISSING; a.sound = std::move(sound); }
      for (Voice& v : voices) if (v.waiting && v.asset == id) {
        if (again) { now = true; continue; }
        if (a.sound) attach(v, a.sound);
        else { v.waiting = false; if (!v.snd) { v.done = true; wanted = a.text; } }
      }
    }
    if (again) request(id, now);
    if (!wanted.empty()) noteMissing(wanted.substr(0, wanted.find('\n')));
  }
  void read(bool all) {   // a reader thread
#if defined(NC_WINDOWS)
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);   // the MP3 decoder is COM
#endif
    for (;;) {
      Job job;
      {
        std::unique_lock<std::mutex> lock(jobMu);
        jobReady.wait(lock, [&] { return quit || !urgent.empty() || (all && !early.empty()); });
        if (quit) break;
        auto& from = urgent.empty() ? early : urgent;
        job = std::move(from.front()); from.pop_front();
      }
      std::shared_ptr<const FileSource> search;
      { std::lock_guard<std::mutex> g(mu); Asset& a = assets[job.id]; if (a.state != QUEUED && a.state != URGENT) continue; a.state = DECODING; search = mounts; }
      std::shared_ptr<const Sound> sound;
      try { sound = decodeCandidates(*search, mapArchive, job.text, rate); }
      catch (const std::exception& e) { logf("sound: %s: %s", job.text.substr(0, job.text.find('\n')).c_str(), e.what()); }
      deliver(job.id, std::move(sound), search.get());
    }
#if defined(NC_WINDOWS)
    if (SUCCEEDED(com)) CoUninitialize();
#endif
  }
  void request(uint32_t id, bool now) {
    Job job{id, {}};
    {
      std::lock_guard<std::mutex> g(mu);
      Asset& a = assets[id];
      if (a.state == READY || a.state == DECODING || a.state == URGENT || (!now && a.state != NONE)) return;
      a.state = now ? URGENT : QUEUED; job.text = a.text;
    }
    { std::lock_guard<std::mutex> g(jobMu); (now ? urgent : early).push_back(std::move(job)); }
    jobReady.notify_all();
  }
  void stopReaders() {
    { std::lock_guard<std::mutex> g(jobMu); quit = true; early.clear(); urgent.clear(); }
    jobReady.notify_all();
    for (std::thread& t : readers) if (t.joinable()) t.join();
  }

  // ---- the core's side
  bool core = false;
  CrSoundFacts facts{}; std::vector<uint32_t> live, wanted;
  std::vector<uint8_t> payload, message;
  template <class T> Impl& put(T value) { return bytes(&value, sizeof value); }
  Impl& bytes(const void* data, size_t n) { const auto* p = (const uint8_t*)data; payload.insert(payload.end(), p, p + n); return *this; }
  Impl& op(uint8_t what) { payload.clear(); return put(what); }
  // Sends the op; its answer, if any, goes into `answer` (record type `type`). False = the live core is not current or did not answer.
  bool send(uint16_t type = 0, void* answer = nullptr, size_t size = 0) {
    uint8_t out[256]; uint32_t n = 0, got = 0;
    message.resize(payload.size() + 16);
    if (!core_record_put(message.data(), (uint32_t)message.size(), &n, CR_SOUND_INPUT, 1, payload.data(), (uint32_t)payload.size())) return false;
    if (!coreFrameExchange(message.data(), n, out, (uint32_t)sizeof out, got)) return false;
    CoreRecordReader r = {out, got, 0}; CoreRecord c;
    while (core_record_next(&r, &c)) if (c.type == type && c.version == 1) { memcpy(answer, c.payload, std::min<size_t>(c.size, size)); return true; }
    return !answer;
  }
  std::shared_ptr<const Sound> generated(uint32_t recipe) {   // a sample the core makes itself
    uint8_t head[9] = {};
    const auto ask = [&](float* to, uint32_t cap) {
      op(CR_SOUND_OP_RENDER).put(recipe).put(uint32_t(rate)).put(uint64_t(uintptr_t(to))).put(cap);
      return send(CR_SOUND_PCM, head, sizeof head);
    };
    if (!ask(nullptr, 0) || head[0] != 2) return nullptr;
    std::vector<float> pcm(core_rd32(head + 1));
    if (pcm.empty() || !ask(pcm.data(), (uint32_t)pcm.size()) || head[0] != 0) return nullptr;
    return makeSound(pcm, 1, int(core_rd32(head + 5)), rate);
  }
  void apply(const CrSoundAnswer& answer) {
    for (uint32_t i = 0; i < answer.assetCount; ++i) {
      CrSoundAsset row{}; memcpy(&row, (const uint8_t*)uintptr_t(answer.assets) + size_t(i) * answer.assetStride, std::min<size_t>(sizeof row, answer.assetStride));
      if (row.id >= 65536) continue;
      std::shared_ptr<const Sound> sound = row.recipe ? generated(row.recipe) : nullptr;
      {
        std::lock_guard<std::mutex> g(mu);
        if (row.id >= assets.size()) assets.resize(size_t(row.id) + 1);
        Asset& a = assets[row.id];
        a.late = (row.flags & CR_SOUND_ASSET_LATE) != 0;
        a.text.assign((const char*)uintptr_t(row.text), row.text ? row.textLength : 0);
        if (row.recipe || a.text.empty()) { a.state = sound ? READY : MISSING; a.sound = std::move(sound); }
      }
      if (row.flags & CR_SOUND_ASSET_EARLY) request(row.id, false);
    }
    wanted.clear(); bool late = false;
    {
      std::lock_guard<std::mutex> g(mu);
      knee = answer.knee; range = answer.range;
      for (uint32_t i = 0; i < answer.commandCount; ++i) {
        CrSoundCommand c{}; memcpy(&c, (const uint8_t*)uintptr_t(answer.commands) + size_t(i) * answer.commandStride, std::min<size_t>(sizeof c, answer.commandStride));
        auto v = std::find_if(voices.begin(), voices.end(), [&](const Voice& x) { return uint32_t(x.id) == c.voice; });
        if (c.what == CR_SOUND_STOP) { if (v != voices.end()) voices.erase(v); continue; }
        if (c.what == CR_SOUND_START) {
          if (v != voices.end()) continue;
          Voice fresh; fresh.id = int(c.voice); fresh.loop = (c.flags & CR_SOUND_LOOP) != 0; fresh.phase = c.phase; fresh.seconds = c.limit; fresh.fadeSeconds = c.fade;
          voices.push_back(std::move(fresh)); v = voices.end() - 1; ++played;
        }
        if (v == voices.end()) continue;
        memcpy(v->mono, c.mono, sizeof v->mono); memcpy(v->stereo, c.stereo, sizeof v->stereo);
        v->held = (c.flags & CR_SOUND_HELD) != 0;
        if (c.what != CR_SOUND_START && c.what != CR_SOUND_SAMPLE) continue;
        if (c.asset >= assets.size()) { if (!v->snd) v->done = true; continue; }
        const Asset& a = assets[c.asset];
        v->asset = c.asset;
        if (a.state == READY) attach(*v, a.sound);
        else { v->waiting = true; wanted.push_back(c.asset); late = late || a.late; }
      }
    }
    if (late && lateSample) lateSample();   // its archive may have come since
    for (uint32_t id : wanted) {
      bool gone;   // looked for before and not there; a late one is looked for again
      { std::lock_guard<std::mutex> g(mu); const Asset& a = assets[id]; gone = a.text.empty() || (a.state == MISSING && !a.late); }
      if (gone) deliver(id, nullptr); else request(id, true);
    }
  }
  bool open() {   // before the device runs
    voices.reserve(192); live.reserve(192); wanted.reserve(192); payload.reserve(4096); message.reserve(4096);
    assets.clear(); quit = false;
    mounts = std::make_shared<const FileSource>(files->snapshot());
    CrSoundAnswer answer{};
    op(CR_SOUND_OP_OPEN).put(uint32_t(rate));
    if (!send(CR_SOUND_LIST, &answer, sizeof answer) || !(answer.flags & CR_SOUND_A_READY)) return false;
    core = true;
    apply(answer);   // (CR_SOUND_A_MORE: the first frame gets the rest)
    for (int i = 0; i < 2; ++i) readers[i] = std::thread([this, i] { read(i == 0); });
    return true;
  }
  void service() {
    for (int pass = 0; pass < 64; ++pass) {
      live.clear();
      {
        std::lock_guard<std::mutex> g(mu);
        for (size_t i = voices.size(); i-- > 0;) if (voices[i].done) voices.erase(voices.begin() + (long)i);
        for (const Voice& v : voices) live.push_back(uint32_t(v.id));
      }
      facts.live = uint64_t(uintptr_t(live.data())); facts.liveCount = uint32_t(live.size());
      CrSoundAnswer answer{};
      op(CR_SOUND_OP_FRAME).put(facts);
      const bool answered = send(CR_SOUND_LIST, &answer, sizeof answer);
      logCoreState("sounds", answered, answered ? "CR_SOUND_LIST" : "CR_SOUND_INPUT", "no commands came back for this frame; nothing new is heard until they do");
      if (!answered) return;
      if (answer.flags & CR_SOUND_A_LOST) logf("session audio overflow; draining retained cues");
      apply(answer);
      if (!(answer.flags & CR_SOUND_A_MORE)) return;
    }
  }

  void mix(float* out, uint32_t frames) {
    memset(out, 0, (size_t)frames * (size_t)channels * sizeof(float));
    std::lock_guard<std::mutex> g(mu);
    for (Voice& v : voices) {
      if (v.done || v.held || !v.snd) continue;
      const Sound& s = *v.snd;
      for (uint32_t f = 0; f < frames; ++f) {
        if (v.pos >= v.limit) { if (v.loop) v.pos = 0; else break; }
        float l, r;
        if (s.channels == 1) { l = r = s.data[v.pos]; l *= v.mono[0]; r *= v.mono[1]; }
        else { const float a = s.data[v.pos * 2], b = s.data[v.pos * 2 + 1]; l = a * v.stereo[0] + b * v.stereo[1]; r = a * v.stereo[2] + b * v.stereo[3]; }
        const float level = v.fade ? std::min(1.f, float(v.limit - v.pos) / float(v.fade)) : 1.f;
        float* o = out + (size_t)f * (size_t)channels;
        o[0] += l * level;
        if (channels > 1) o[1] += r * level;
        ++v.pos;
      }
      if (v.pos >= v.limit && !v.loop) v.done = true;
    }
    for (uint32_t i = 0; i < frames * (uint32_t)channels; ++i) {   // soft above the knee, never past knee + range
      const float x = out[i], a = std::fabs(x);
      out[i] = a <= knee ? x : std::copysign(knee + range * std::tanh((a - knee) / range), x);
    }
  }
  void begin();
  void close() { stopReaders(); core = false; }
};

void Audio::Impl::begin() {
  logCoreState("sounds", open(), "CR_SOUND_LIST", "the core did not answer the sound open: no sound");
}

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
  Impl& a = *m; a.files = files; a.mapArchive = mapArchive; CoInitializeEx(nullptr, COINIT_MULTITHREADED);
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
  a.begin();
  { BYTE* buf; if (SUCCEEDED(a.render->GetBuffer(a.bufferFrames, &buf))) { memset(buf, 0, (size_t)a.bufferFrames * (size_t)a.channels * 4); a.render->ReleaseBuffer(a.bufferFrames, 0); } }
  a.run = true; a.thread = std::thread([&a] { a.loop(); }); if (FAILED(a.client->Start())) { a.run = false; a.thread.join(); return false; }
  a.st.rate = a.rate; a.st.channels = a.channels; a.st.periodMs = periodMs; a.st.lowLatency = low;
  logf("audio: %d Hz, %d channels, %s period %.1f ms, buffer %u frames", a.rate, a.channels, low ? "low-latency" : "default", periodMs, a.bufferFrames);
  return true;
}

void Audio::shutdown() {
  Impl& a = *m; a.close(); if (a.run) { a.run = false; if (a.event) SetEvent(a.event); if (a.thread.joinable()) a.thread.join(); if (a.client) a.client->Stop(); }
  if (a.render) { a.render->Release(); a.render = nullptr; } if (a.client) { a.client->Release(); a.client = nullptr; } if (a.event) { CloseHandle(a.event); a.event = nullptr; }
  a.voices.clear(); a.assets.clear();
}

#else
static void SDLCALL sdlFeed(void* user, SDL_AudioStream* stream, int additional, int) {
  Audio::Impl& a = *(Audio::Impl*)user; if (additional <= 0) return;
  const uint32_t frames = (uint32_t)additional / (uint32_t)(sizeof(float) * (size_t)a.channels); if (!frames) return;
  static thread_local std::vector<float> buf; buf.resize((size_t)frames * (size_t)a.channels); a.mix(buf.data(), frames);
  SDL_PutAudioStreamData(stream, buf.data(), (int)(buf.size() * sizeof(float)));
}

bool Audio::init(const FileSource* files, int mapArchive) {
  Impl& a = *m; a.files = files; a.mapArchive = mapArchive;
  if (!SDL_WasInit(SDL_INIT_AUDIO)) return false;
  SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");   // a small buffer: about 5 ms at 48 kHz (the backend may round it)
  SDL_AudioSpec spec; SDL_zero(spec); spec.format = SDL_AUDIO_F32; spec.channels = 2; spec.freq = 48000;
  a.rate = spec.freq; a.channels = spec.channels;
  a.begin();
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
  Impl& a = *m; a.close(); a.run = false; if (a.stream) { SDL_DestroyAudioStream(a.stream); a.stream = nullptr; }
  a.voices.clear(); a.assets.clear();
}

#endif

void Audio::onLateSample(std::function<void()> mount) { m->lateSample = std::move(mount); }
void Audio::service() {
  Impl& a = *m;
  if (!a.core) return;
  const int64_t started = qpcNow();
  a.service();
  const double ms = double(qpcNow() - started) * 1000.0 / double(qpcFrequency());
  if (ms > 1.0) logf("QRAZY sound-slow: %.2f ms", ms);
}
void Audio::setListener(const double pos[3], double yaw) {
  for (int k = 0; k < 3; ++k) m->facts.ear[k] = pos[k];
  m->facts.yaw = yaw;
}
void Audio::setBackground(bool background) { m->facts.flags = background ? CR_SOUND_F_BACKGROUND : 0; }
bool Audio::loaded() const {
  std::lock_guard<std::mutex> g(m->mu);
  return std::none_of(m->assets.begin(), m->assets.end(), [](const Impl::Asset& a) { return a.state == Impl::QUEUED || a.state == Impl::URGENT || a.state == Impl::DECODING; });
}
void Audio::setHost(const J* host) {
  if (!m->core || !host) return;
  for (const auto& [name, value] : host->o) {
    if (name.size() > 255) continue;
    char number[40]; std::string text;
    if (value.t == J::Str) text = value.s;
    else if (value.t == J::Bool) text = value.b ? "true" : "false";
    else if (value.t == J::Num) { snprintf(number, sizeof number, "%.17g", value.n); text = number; }
    else continue;
    m->op(CR_SOUND_OP_SET).put(uint8_t(name.size())).bytes(name.data(), name.size()).bytes(text.data(), text.size()).send();
  }
}
void Audio::fact(const J& j) {
  if (!m->core) return;
  QcCue place{}; const bool placed = soundPosition(place, j.get("pos"));
  const std::string name = j.str("name");
  m->op(CR_SOUND_OP_FACT).put(int32_t(soundInt(j.num("kind")))).put(int32_t(soundInt(j.num("flags")))).put(int32_t(soundInt(j.num("emitter")))).put(int32_t(soundInt(j.num("group"))))
    .put(j.num("gain")).put(uint8_t(placed)).bytes(place.pos, sizeof place.pos).bytes(name.data(), name.size()).send();
}
void Audio::watched(const std::string& text, int followed, double receivedAt) {
  if (m->core) m->op(CR_SOUND_OP_WATCHED).put(receivedAt).put(int32_t(followed)).bytes(text.data(), text.size()).send();
}
void Audio::watchedDue(double time, int followed) {
  if (m->core) m->op(CR_SOUND_OP_WATCHED_DUE).put(time).put(int32_t(followed)).send();
}
void Audio::watchedClear() {
  if (m->core) m->op(CR_SOUND_OP_WATCHED_CLEAR).send();
}
void Audio::test(const std::string& name) {
  if (m->core) m->op(CR_SOUND_OP_TEST).bytes(name.data(), name.size()).send();
}
void Audio::filesChanged() {
  Impl& a = *m;
  if (!a.core) return;
  auto now = std::make_shared<const FileSource>(a.files->snapshot());
  std::lock_guard<std::mutex> g(a.mu);
  a.mounts.swap(now);
  for (Impl::Asset& asset : a.assets) if (asset.state == Impl::MISSING && !asset.text.empty()) asset.state = Impl::NONE;
}

AudioStats Audio::stats() const { AudioStats s = m->st; s.underruns = m->underruns; s.played = m->played; s.missing = m->missing; std::lock_guard<std::mutex> g(m->mu); s.voices = (int)m->voices.size(); return s; }

}  // namespace nc
