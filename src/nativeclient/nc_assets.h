// Files and images. A FileSource answers "give me this game file" (an extracted directory now; pk3 archives are a later FileSource). Decoding: TGA by hand, PNG/JPEG through WIC.
#pragma once
#include <chrono>
#include "nc_vk.h"
#include <string>
#include <vector>
#include <map>
#include <memory>

namespace nc {

// Game files from a loose directory and any number of .pk3 (zip) archives. Lookup is case-insensitive and forward-slash. The first mount that has a name wins, so mount the highest priority first
// (a map's own archive before the shared libraries); the loose directory `root`, when set, is searched after the archives.
struct FileSource {
  std::string root;   // directory with extracted game files, forward slashes (may be empty)
  FileSource();
  ~FileSource();
  FileSource(const FileSource&) = delete; FileSource& operator=(const FileSource&) = delete;
  FileSource(FileSource&&) noexcept; FileSource& operator=(FileSource&&) noexcept;
  FileSource snapshot() const;   // capture the current mounts before handing reads to another thread
  bool mountZip(const std::string& path, std::string* error = nullptr, uint64_t offset = 0, int shaderTier = 2);   // offset: where the archive starts inside the file (the asset store's QAS1 header is 4096 bytes)   // false = unreadable / not a zip
  bool read(const std::string& rel, std::vector<uint8_t>& out, int* archive = nullptr, std::string* actualName = nullptr) const;
  bool readAtMost(const std::string& rel, size_t limit, std::vector<uint8_t>& out) const;   // from an archive; a larger entry is not unpacked
  bool exists(const std::string& rel) const;
  std::vector<std::string> listArchiveEntries(int archive) const;   // entry names of one mounted archive only (empty if out of range)
  // Every archive entry named `stem` + one of `exts`, where the '#' in stem stands for any digits, in mount order and without its extension.
  std::vector<std::string> numbered(const std::string& stem, const std::vector<std::string>& exts) const;
  struct ShaderSource { int tier; std::vector<uint8_t> bytes; };
  bool readShaderSources(int selectedArchive, std::vector<ShaderSource>& out) const;
  // One file placed at a virtual path (e.g. a model the asset store holds as a QAS1 file): `size` bytes at `offset` of `path`.
  bool mountFile(const std::string& virtualPath, const std::string& path, uint64_t offset, uint64_t size);
  bool readFrom(int archive, const std::string& rel, std::vector<uint8_t>& out) const;
  int archiveCount() const;
  void append(FileSource&& other);   // other's archives after the ones mounted here (lowest priority; earlier archive indices stay)
 private:
  bool readEntry(int archive, unsigned index, std::vector<uint8_t>& out) const;
  struct Zip; std::vector<std::shared_ptr<Zip>> zips_;
  struct VFile { std::string name, path; uint64_t offset, size; }; std::vector<VFile> vfiles_;
};

std::string lowerStr(std::string s);
// name = a game path with or without extension; tries as given, then .tga .jpg .jpeg .png. false = not found or undecodable. Rows are top-down.
// Running totals of this thread's texture work, for QRAZY_TRACE_MAP_LOAD.
struct TextureTimes { double read = 0, decode = 0, picmip = 0, upload = 0; int images = 0; };
inline thread_local TextureTimes textureTimes;
// Adds its scope's duration to one total.
struct AddTime {
  double& total;
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  explicit AddTime(double& t) : total(t) {}
  ~AddTime() { total += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
};

bool loadImage(const FileSource& fs, const std::string& name, std::vector<uint8_t>& rgba, int& w, int& h);
bool decodeEncodedImage(const uint8_t* data, size_t len, std::vector<uint8_t>& rgba, int& w, int& h, int maxSide = 0);   // PNG / JPEG in memory; maxSide: a larger one is refused before it is unpacked

// Bound temporary staging memory while warming a map. Flush before drawing its images.
class TextureUploadBatch {
 public:
  explicit TextureUploadBatch(const Context& context) : context_(context) {}
  TextureUploadBatch(const TextureUploadBatch&) = delete;
  ~TextureUploadBatch() { flush(); }
  void add(Image image, Buf staging, uint32_t mips);
  void flush();
 private:
  const Context& context_;
  struct Upload { Image image; Buf staging; uint32_t mips; };
  std::vector<Upload> pending_;
  size_t bytes_ = 0;
};

// Worker preparation only. Queue submission stays on the render thread.
Image stageTexture(const Context&, const uint8_t*, int, int, bool, bool, Buf&, uint32_t&, ResourceSet* staging = nullptr);
void recordTextureUpload(VkCommandBuffer, const Image&, const Buf&, uint32_t);
// RGBA8 UNORM texture with a full mip chain made by blits. flipRows: the game's textures are stored bottom-up for GL.
Image makeTexture(const Context& c, const uint8_t* rgba, int w, int h, bool flipRows, bool srgb = false, const char* caller = __builtin_FUNCTION(), TextureUploadBatch* batch = nullptr);   // srgb: the texels are sRGB-encoded colour (the map's images, as the frame packet says) and are sampled to linear; false: linear data (lightmap pages, the HUD)

}  // namespace nc
