// Something the page gave the running match (op "object"): the files it names, unpacked by a worker, and what the core's rows say about it (CR_PAGE_GIVE ... CR_PAGE_MOUNT). What it is, only the core knows.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace nc {
struct PageObject {
  static constexpr size_t FILES = 8, NUMBERS = 8, TEXT = 64, FILE_BYTES = 16u << 20, INLINE_BYTES = 8u << 20; static constexpr int IMAGE_SIDE = 4096, IMAGES = 4;
  struct File {
    std::string archive, entry; uint64_t offset = 0;   // a file of the asset store, where its contents start, and the entry wanted of it ("": all of it)
    std::string base64;                                // or its bytes, as the page sent them
    std::vector<uint8_t> bytes; int w = 0, h = 0;      // read: w, h only for an image's pixels
  };
  bool mount = false;   // archives that join the match's files; else an object for the core
  int type = 0; std::string text; std::vector<double> numbers; std::vector<File> files;
};
bool readPageObject(PageObject& object);   // on a worker: every file's bytes. False: one cannot be read or is too large
bool unpackPageImage(PageObject& object, int file, double at, double bytes);   // on a worker: the PNG or JPEG there becomes the next file
}
