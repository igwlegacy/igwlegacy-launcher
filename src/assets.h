// Files from assets/ compiled into the executable (see cmake/EmbedFile.cmake
// and the igwl_embed() calls in CMakeLists.txt).
#ifndef IGWL_ASSETS_H
#define IGWL_ASSETS_H

#include <cstddef>

namespace igwl {
namespace assets {

// assets/logo_flat.png, shown at the left of the launcher window.
extern const unsigned char logo_flat_png[];
extern const std::size_t logo_flat_png_size;

// assets/igw-steam-31700-11348.sha256, the SHA-256 of every file of the
// Steam version, as sha256sum prints them.
extern const unsigned char retail_sha256[];
extern const std::size_t retail_sha256_size;

}  // namespace assets
}  // namespace igwl

#endif
