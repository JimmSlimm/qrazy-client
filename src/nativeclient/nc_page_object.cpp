#include "nc_page_object.h"
#include "nc_assets.h"
#include "nc_match.h"
#include <cstdio>
#include <filesystem>
namespace nc {
static bool readStored(PageObject::File& f) {
  if (!f.entry.empty()) { FileSource pack; return pack.mountZip(f.archive, nullptr, f.offset) && pack.readAtMost(f.entry, PageObject::FILE_BYTES, f.bytes); }
  std::error_code error; const uint64_t size = std::filesystem::file_size(f.archive, error); if (error || size <= f.offset || size - f.offset > PageObject::FILE_BYTES) return false;
  FILE* in = fopen(f.archive.c_str(), "rb"); if (!in) return false; f.bytes.resize((size_t)(size - f.offset));
  const bool ok = fseek(in, (long)f.offset, SEEK_SET) == 0 && fread(f.bytes.data(), 1, f.bytes.size(), in) == f.bytes.size(); fclose(in); return ok;
}
bool readPageObject(PageObject& object) {
  for (PageObject::File& f : object.files) {
    if (f.archive.empty()) { f.bytes = unbase64(f.base64); std::string().swap(f.base64); } else if (!readStored(f)) return false;
    if (f.bytes.empty()) return false;
  }
  return true;
}
bool unpackPageImage(PageObject& object, int file, double at, double bytes) {
  if (file < 0 || (size_t)file >= object.files.size()) return false; const auto& from = object.files[(size_t)file].bytes; const double size = (double)from.size();
  if (!(at >= 0 && bytes > 0 && at < size && bytes <= size - at)) return false;
  PageObject::File image; if (!decodeEncodedImage(from.data() + (size_t)at, (size_t)bytes, image.bytes, image.w, image.h, PageObject::IMAGE_SIDE)) return false;
  object.files.push_back(std::move(image)); return true;
}
}
