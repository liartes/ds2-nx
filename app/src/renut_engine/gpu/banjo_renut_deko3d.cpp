// banjo-nx (2026-10-17): Renut's renderer on plume's deko3d back end (banjo_renut_deko3d.h, docs/deko3d-renderer.md).
#include "renut_engine/gpu/render/ds2_const_fold.h"
#include "renut_engine/gpu/banjo_renut_deko3d.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <unistd.h>  // ftruncate (LoadCache)

#include <fmt/format.h>
#include <rex/logging.h>
#include <zstd.h>

#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/gpu/shaders/shader_cache.h"  // peggle2-nx: MissingGameShaders

#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif

// The GLSL package (tools/deko3d_shader_package.py: deko3d_glsl_switch.cpp embeds it); absent from builds made without
// one, hence weak.
extern const uint8_t g_deko3dGlslPackage[] __attribute__((weak));
extern const size_t g_deko3dGlslPackageSize __attribute__((weak));

#include <rex/cvar.h>  // ds2-nx (2026-11-18)
REXCVAR_DECLARE(bool, ds2_renut_builtin_shaders);  // render/shader_library.cpp
REXCVAR_DEFINE_BOOL(banjo_deko3d_compile_lend_draw_only, true, "Banjo/Enhancements",
                    "The base's port 591 (Theft4-NX): a blocking shader compile raises the uam thread to the waiting "
                    "thread's priority only when that thread draws; a background waiter (the pipeline prebuild worker) "
                    "lends nothing. false: every waiter lends, as before");
REXCVAR_DECLARE(bool, ds2_depth_compression_shadows);
REXCVAR_DECLARE(bool, ds2_depth_bias_absolute);
REXCVAR_DECLARE(int32_t, ds2_diag_barrier_every_draw);  // banjo_renut_tuning.cpp (ds2-nx 2026-11-21)
REXCVAR_DECLARE(bool, ds2_diag_barrier_copies);  // (2026-11-22)
REXCVAR_DECLARE(bool, ds2_upload_clean_invalidate);  // (2026-11-23)
namespace banjo::renut_gpu::deko3d {

namespace {

#pragma pack(push, 1)
struct PackageHeader {
  char magic[4];
  uint32_t version, count, dictSize, tableOffset, dataOffset, reserved[2];
};
struct PackageEntry {
  uint64_t hash;
  uint32_t offset, compressedSize, size, stage;
  uint32_t boolMask[8];
};
#pragma pack(pop)
static_assert(sizeof(PackageEntry) == 56, "tools/deko3d_shader_package.py's entry");

// One GLSL package: the one built into the NRO, or (peggle2-nx, 2026-10-20; sa2-nx 1.0.3) deko3d_glsl.bin beside it,
// which the web installer makes from the player's own game files (a build for distribution carries no translated
// game shader: DS2_RENUT_RELEASE_SHADERS).
struct Package {
  bool ok = false;
  std::vector<uint8_t> file;  // the file's bytes (the built-in package is used in place)
  const uint8_t *base = nullptr;
  size_t size = 0;
  const PackageHeader *header = nullptr;
  const PackageEntry *entries = nullptr;
  const uint8_t *data = nullptr;
  ZSTD_DDict *dict = nullptr;  // none when the package has no dictionary (the installer's: raw zstd frames)
  std::mutex mutex;            // the decompression context
  ZSTD_DCtx *dctx = nullptr;
};

// Index 0: beside the NRO (looked up first), 1: built in.
struct Packages {
  // ds2-nx (2026-11-18): opened at the first call, and deko3d_glsl.bin read again at later calls while it is missing:
  // the console's own install writes it at OnPostLoadXexImage, after the renderer's first look (PackageScales at the
  // first resolution latch). Once it is there (or the built-in one is), nothing more is tried.
  std::mutex mutex;
  std::atomic<bool> settled{false};
  bool builtin_tried = false, missing_logged = false;
  Package source[2];
};
Packages g_packages;

bool Attach(Package &p, const uint8_t *base, size_t size, const char *what) {
  if (size < sizeof(PackageHeader))
    return false;
  const auto *h = reinterpret_cast<const PackageHeader *>(base);
  const uint64_t table_end = uint64_t(h->tableOffset) + uint64_t(h->count) * sizeof(PackageEntry);
  if (std::memcmp(h->magic, "BDKG", 4) != 0 || h->version != 1 || sizeof(PackageHeader) + uint64_t(h->dictSize) > size ||
      table_end > size || h->dataOffset > size) {
    REXLOG_ERROR("[deko3d] {}: not a GLSL package this build reads", what);
    return false;
  }
  const auto *entries = reinterpret_cast<const PackageEntry *>(base + h->tableOffset);
  for (uint32_t i = 0; i < h->count; ++i) {
    if (uint64_t(h->dataOffset) + entries[i].offset + entries[i].compressedSize > size ||
        (i && entries[i - 1].hash >= entries[i].hash)) {
      REXLOG_ERROR("[deko3d] {}: entry {} out of bounds or out of order", what, i);
      return false;
    }
  }
  p.base = base;
  p.size = size;
  p.header = h;
  p.entries = entries;
  p.data = base + h->dataOffset;
  p.dict = h->dictSize ? ZSTD_createDDict(base + sizeof(PackageHeader), h->dictSize) : nullptr;
  p.dctx = ZSTD_createDCtx();
  p.ok = p.dctx && (p.dict || !h->dictSize);
  return p.ok;
}

Packages &Open() {
  Packages &all = g_packages;
  if (all.settled.load(std::memory_order_acquire))
    return all;
  std::lock_guard<std::mutex> lock(all.mutex);
  if (all.settled.load(std::memory_order_relaxed))
    return all;
  // peggle2-nx: deko3d_glsl.bin beside the NRO first.
  if (!all.source[0].ok) {
    const std::string path = NextToExecutable("deko3d_glsl.bin").string();
    if (FILE *f = std::fopen(path.c_str(), "rb")) {
      Package &p = all.source[0];
      std::fseek(f, 0, SEEK_END);
      const long n = std::ftell(f);
      std::fseek(f, 0, SEEK_SET);
      if (n > 0) {
        p.file.resize(size_t(n));
        if (std::fread(p.file.data(), 1, p.file.size(), f) != p.file.size())
          p.file.clear();
      }
      std::fclose(f);
      if (Attach(p, p.file.data(), p.file.size(), path.c_str()))
        REXLOG_INFO("[deko3d] GLSL package {}: {} shaders, {} KB", path, p.header->count, p.size >> 10);
    }
  }
  // ds2-nx (2026-11-18, from operation-darkness-nx of 2026-10-27): without the built-in one when the console made the
  // game's shaders itself.
  if (!all.builtin_tried) {
    all.builtin_tried = true;
    if (REXCVAR_GET(ds2_renut_builtin_shaders) && &g_deko3dGlslPackageSize != nullptr &&
        g_deko3dGlslPackageSize >= sizeof(PackageHeader) &&
        Attach(all.source[1], g_deko3dGlslPackage, g_deko3dGlslPackageSize, "the NRO's GLSL package"))
      REXLOG_INFO("[deko3d] GLSL package: {} shaders, {} KB in the NRO", all.source[1].header->count,
                  g_deko3dGlslPackageSize >> 10);
  }
  if (all.source[0].ok || all.source[1].ok) {
    all.settled.store(true, std::memory_order_release);
  } else if (!all.missing_logged) {
    all.missing_logged = true;
    REXLOG_WARN("[deko3d] no GLSL package yet (deko3d_glsl.bin beside the NRO, or built in): looked for again until "
                "there is one (the console's install writes it)");
  }
  return g_packages;
}

struct Found {
  Package *package = nullptr;
  const PackageEntry *entry = nullptr;
};

// ds2-nx (from operation-darkness-nx, 2026-10-27, point 5): GLSL translated during play (AddRuntimeGlsl).
struct RuntimeGlsl {
  uint32_t stage;
  std::string glsl;
  uint32_t bool_mask[8];
};
std::mutex g_runtime_mutex;
std::unordered_map<uint64_t, RuntimeGlsl> g_runtime_glsl;

Found Find(Packages &all, uint64_t hash) {
  for (Package &p : all.source) {
    if (!p.ok)
      continue;
    const PackageEntry *begin = p.entries, *end = p.entries + p.header->count;
    const PackageEntry *it =
        std::lower_bound(begin, end, hash, [](const PackageEntry &e, uint64_t h) { return e.hash < h; });
    if (it != end && it->hash == hash)
      return {&p, it};
  }
  return {};
}

// ---- the DKSH cache next to the NRO: "BDKC", version, the compiler's tag, then records (u64 key, u32 size, DKSH)
// uam 1.1.0 with SwitchWakerHD's 8 patches and banjo-nx's passes (bnx3, 2026-10-18: with the value numbering).
// banjo-nx (2026-10-20): bnx4 with uam banjo flag 1024 (the 128-bit bone rows) in the default flags: a cache
// compiled before is another compiler's.
// ds2-nx (2026-12-09): ds01 with the base's uam patches 9, 10 and 14 (a chained multiply's lost power of two, an
// inverted SET_AND / SET_OR zero test, every float multiply in the Xenos' rule by FMZ): binaries compiled before differ.
constexpr char kCacheTag[16] = "uam110-sw8-ds01";

constexpr uint32_t kDkshMagic = 0x48534B44u;  // "DKSH", the first word of every record's data

struct DkshCache {
  std::mutex mutex;
  FILE *file = nullptr;
  std::unordered_map<uint64_t, std::pair<long, uint32_t>> index;  // key -> offset of the DKSH, size
  long end = 0;  // the end of the last whole record: where the next one is written
  bool read_only = false;  // a write failed: no more records
  uint64_t added = 0, hits = 0, misses = 0;
  std::string path;
};
DkshCache g_cache;

void LoadCache() {
  DkshCache &c = g_cache;
  // banjo-nx (2026-10-18): the code uam makes with other flags (banjo_deko3d_uam_prmt, banjo_deko3d_uam_gvn off) has a
  // cache of its own.
  const unsigned flags = Deko3DUamFlags();
  c.path = NextToExecutable(flags == 1471u ? std::string("deko3d_shaders.bin")
                                          : "deko3d_shaders_f" + std::to_string(flags) + ".bin").string();
  c.file = std::fopen(c.path.c_str(), "r+b");
  bool fresh = c.file == nullptr;
  if (c.file) {
    char head[24] = {};
    if (std::fread(head, 1, sizeof(head), c.file) != sizeof(head) || std::memcmp(head, "BDKC", 4) != 0 ||
        std::memcmp(head + 8, kCacheTag, sizeof(kCacheTag)) != 0) {
      REXLOG_INFO("[deko3d] DKSH cache {}: another compiler's or unreadable; starting it over", c.path);
      std::fclose(c.file);
      c.file = nullptr;
      fresh = true;
    }
    else {
      std::fseek(c.file, 0, SEEK_END);
      const long length = std::ftell(c.file);
      // Records up to the first that is not whole: its size runs past the end, or its data is not a DKSH (an append
      // the process did not finish). The file is cut there and new records follow the good ones. Before, appends
      // went after such a record, where the next start's walk never found them: Ryujinx runs 20-22 compiled the same
      // ~30 shaders on every start.
      long at = sizeof(head);
      for (;;) {
        uint64_t key;
        uint32_t size, magic;
        if (at + 16 > length || std::fseek(c.file, at, SEEK_SET) != 0 || std::fread(&key, sizeof(key), 1, c.file) != 1 ||
            std::fread(&size, sizeof(size), 1, c.file) != 1 || std::fread(&magic, sizeof(magic), 1, c.file) != 1)
          break;
        if (size < 64 || size > (16u << 20) || at + 12 + long(size) > length || magic != kDkshMagic)
          break;
        c.index[key] = {at + 12, size};
        at += 12 + long(size);
      }
      c.end = at;
      if (at != length) {
        REXLOG_WARN("[deko3d] DKSH cache {}: {} bytes after the last whole record ({} of them) dropped", c.path,
                    length - at, c.index.size());
        std::fflush(c.file);
        if (ftruncate(fileno(c.file), at) != 0)
          REXLOG_WARN("[deko3d] DKSH cache {}: could not be cut; new records overwrite the rest", c.path);
      }
    }
  }
  if (fresh) {
    c.file = std::fopen(c.path.c_str(), "w+b");
    if (c.file) {
      char head[24] = {'B', 'D', 'K', 'C', 1, 0, 0, 0};
      std::memcpy(head + 8, kCacheTag, sizeof(kCacheTag));
      std::fwrite(head, 1, sizeof(head), c.file);
      std::fflush(c.file);
      c.end = sizeof(head);
    }
  }
  REXLOG_INFO("[deko3d] DKSH cache {}: {} variants{}", c.path, c.index.size(), c.file ? "" : " (cannot write it)");
}

}  // namespace

bool PackageAvailable() {
  Packages &all = Open();
  return all.source[0].ok || all.source[1].ok;
}

bool PackageScales() {
  // sa2-nx (2026-10-20, 1.0.3.1): a package made with tools/deko3d_glsl_opt.py's pass scale1 (1.0.3's, from an older
  // installer page) has every texture's scale code folded to 0: drawn above 1x, its shaders would take host texel
  // sizes for guest ones. The passes leave the code's read, "(... >> 26u) & 7u", in every shader that has one (SA2:
  // 5 pixel shaders without scale1, none with it), so a package scales when each package in use has it somewhere.
  // ds2-nx (2026-11-18): answered (and kept) only once a package is there: the first latch can come before the
  // console's install has written deko3d_glsl.bin.
  static std::atomic<int> known{-1};
  if (const int k = known.load(std::memory_order_acquire); k >= 0)
    return k != 0;
  if (!PackageAvailable())
    return false;
  const bool scales = [] {
    Packages &all = Open();
    static constexpr char kScaleCode[] = ">> 26u) & 7u";
    bool any = false;
    for (Package &p : all.source) {
      if (!p.ok)
        continue;
      any = true;
      bool found = false;
      std::vector<char> text;
      std::lock_guard<std::mutex> lock(p.mutex);
      for (uint32_t i = 0; i < p.header->count && !found; ++i) {
        const PackageEntry &e = p.entries[i];
        text.resize(e.size);
        const size_t n = p.dict ? ZSTD_decompress_usingDDict(p.dctx, text.data(), e.size, p.data + e.offset,
                                                             e.compressedSize, p.dict)
                                : ZSTD_decompressDCtx(p.dctx, text.data(), e.size, p.data + e.offset, e.compressedSize);
        if (ZSTD_isError(n) || n != e.size)
          continue;
        found = std::search(text.begin(), text.end(), kScaleCode, kScaleCode + sizeof(kScaleCode) - 1) != text.end();
      }
      if (!found) {
        REXLOG_WARN("[deko3d] the {} GLSL package was made for 1280x720 only (pass scale1): the game draws at "
                    "1280x720; make deko3d_glsl.bin again with the installer page for 1920x1080 when docked",
                    &p == &all.source[0] ? "deko3d_glsl.bin" : "built-in");
        return false;
      }
    }
    return any;
  }();
  known.store(scales ? 1 : 0, std::memory_order_release);
  return scales;
}

#if defined(PLUME_DEKO3D)

std::unique_ptr<plume::RenderShader> CreateGameShader(plume::RenderDevice *device, uint64_t hash) {
  Packages &all = Open();
  const Found found = Find(all, hash);
  if (!found.entry && device) {
    // opdarkness: translated during play.
    std::vector<uint8_t> blob;
    uint32_t stage = 0;
    {
      std::lock_guard<std::mutex> lock(g_runtime_mutex);
      auto it = g_runtime_glsl.find(hash);
      if (it != g_runtime_glsl.end()) {
        stage = it->second.stage;
        plume::Deko3DShaderBlob header;
        header.stage = stage;
        header.glslSize = uint32_t(it->second.glsl.size());
        header.dkshSize = 0;
        blob.resize(sizeof(header) + it->second.glsl.size());
        std::memcpy(blob.data(), &header, sizeof(header));
        std::memcpy(blob.data() + sizeof(header), it->second.glsl.data(), it->second.glsl.size());
      }
    }
    if (!blob.empty()) {
      auto shader = device->createShader(blob.data(), blob.size(), "main", plume::RenderShaderFormat::DEKO3D);
      if (shader)
        shader->setName(fmt::format("{}_{:016X}", stage == 4 ? "ps" : "vs", hash));
      return shader;
    }
  }
  if (!found.entry || !device) {
    static int logged = 0;
    if ((all.source[0].ok || all.source[1].ok) && logged++ < 16)
      REXLOG_ERROR("[deko3d] shader {:016X} is not in the GLSL package (deko3d_glsl.bin beside the NRO: made by the "
                   "installer from your game files?)", hash);
    return nullptr;
  }
  Package &p = *found.package;
  const PackageEntry *e = found.entry;
  std::vector<uint8_t> blob(sizeof(plume::Deko3DShaderBlob) + e->size);
  plume::Deko3DShaderBlob header;
  header.stage = e->stage;
  header.glslSize = e->size;
  header.dkshSize = 0;
  std::memcpy(blob.data(), &header, sizeof(header));
  {
    std::lock_guard<std::mutex> lock(p.mutex);
    const size_t n = p.dict ? ZSTD_decompress_usingDDict(p.dctx, blob.data() + sizeof(header), e->size,
                                                         p.data + e->offset, e->compressedSize, p.dict)
                            : ZSTD_decompressDCtx(p.dctx, blob.data() + sizeof(header), e->size, p.data + e->offset,
                                                  e->compressedSize);
    if (ZSTD_isError(n) || n != e->size) {
      REXLOG_ERROR("[deko3d] shader {:016X}: the GLSL did not unpack ({})", hash,
                   ZSTD_isError(n) ? ZSTD_getErrorName(n) : "short");
      return nullptr;
    }
  }
  auto shader = device->createShader(blob.data(), blob.size(), "main", plume::RenderShaderFormat::DEKO3D);
  if (shader)
    shader->setName(fmt::format("{}_{:016X}", e->stage == 4 ? "ps" : "vs", hash));
  return shader;
}

namespace {

// One DKSH record at the end of the cache (the store callback, and PrecompileVariant).
void StoreRecord(uint64_t key, const std::vector<uint8_t> &dksh) {
  DkshCache &c = g_cache;
  std::lock_guard<std::mutex> lock(c.mutex);
  if (!c.file || c.read_only || c.index.count(key) || dksh.size() < 64)
    return;
  // One write of the whole record at the end of the last whole one, then flushed: a record cut short (the game
  // closed while writing) is the last one, and the next start drops it (LoadCache).
  const uint32_t size = uint32_t(dksh.size());
  std::vector<uint8_t> record(12 + dksh.size());
  std::memcpy(record.data(), &key, sizeof(key));
  std::memcpy(record.data() + 8, &size, sizeof(size));
  std::memcpy(record.data() + 12, dksh.data(), dksh.size());
  if (std::fseek(c.file, c.end, SEEK_SET) == 0 &&
      std::fwrite(record.data(), 1, record.size(), c.file) == record.size() && std::fflush(c.file) == 0) {
    // peggle2-nx (2026-10-20): fflush only hands the record to the FS service; fsync (libnx: fsFileFlush) has it
    // written out. Without it the last records stayed in Ryujinx's file buffer and were lost when the process was
    // closed (every run compiled the same variant again: 8 of 9 records in the file). Once per new record.
    fsync(fileno(c.file));
    c.index[key] = {c.end + 12, size};
    c.end += long(record.size());
    c.added++;
  }
  else {
    // The SD card full or failing: the records so far keep being read; no more are written (a part of this
    // one may be in the file, after c.end, and the next start drops it).
    REXLOG_WARN("[deko3d] DKSH cache {}: a record could not be written; no more are", c.path);
    c.read_only = true;
  }
}

}  // namespace

PrecompileResult PrecompileVariant(plume::RenderDevice *device, bool pixel_shader, const std::string &source) {
  // plume's key for a variant: FNV-1a 64 of its text (plume_deko3d.cpp fnv1a64, loadVariant).
  uint64_t key = 0xcbf29ce484222325ull;
  for (unsigned char ch : source) {
    key ^= ch;
    key *= 0x100000001b3ull;
  }
  {
    std::lock_guard<std::mutex> lock(g_cache.mutex);
    if (g_cache.index.count(key))
      return PrecompileResult::Cached;
  }
  if (!device)
    return PrecompileResult::Failed;
  std::vector<uint8_t> dksh;
  std::string log;
  // plume's uam thread, the one uam may run on.
  if (!static_cast<plume::Deko3DDevice *>(device)->compile(pixel_shader ? DkStage_Fragment : DkStage_Vertex, source,
                                                           dksh, log)) {
    REXLOG_WARN("[deko3d] uam failed ahead of play: {}", log.substr(0, 300));
    return PrecompileResult::Failed;
  }
  StoreRecord(key, dksh);
  return PrecompileResult::Compiled;
}

void InstallShaderCache() {
  // The back end's messages into this log (plume writes them to stderr otherwise), and into deko3d.log next to the NRO,
  // flushed at each line: the log's buffer is lost when the process dies.
  static FILE *diag = std::fopen(NextToExecutable("deko3d.log").string().c_str(), "w");
  static std::mutex diag_mutex;
  plume::SetDeko3DLogCallback([](const char *message) {
    REXLOG_INFO("[deko3d] {}", message);
    std::lock_guard<std::mutex> lock(diag_mutex);
    if (diag) {
      std::fprintf(diag, "%s\n", message);
      std::fflush(diag);
    }
  });
  // banjo-nx (2026-10-18, GPU bandwidth): depth compression and Zcull, which the device and its textures take.
  plume::Deko3DOptions options;
  options.depthCompression = Deko3DDepthCompressionOn();
  options.depthCompressionSquare = REXCVAR_GET(ds2_depth_compression_shadows);  // ds2-nx (2026-11-21)
  options.depthBiasAbsolute = REXCVAR_GET(ds2_depth_bias_absolute);  // ds2-nx (2026-12-04)
  options.zcull = Deko3DZcullOn();
  options.vsOutputs = Deko3DVsOutputsOn();
  options.uamFlags = Deko3DUamFlags();
  options.mergeBarriers = Deko3DBarrierMergeOn();  // banjo-nx (2026-10-19, GPU)
  options.leanBarriers = Deko3DBarrierLeanOn();
  options.diagBarrierEveryDraw = REXCVAR_GET(ds2_diag_barrier_every_draw);  // ds2-nx (2026-11-21)
  options.uploadCleanInvalidate = REXCVAR_GET(ds2_upload_clean_invalidate);  // ds2-nx (2026-11-23)
  options.diagBarrierCopies = REXCVAR_GET(ds2_diag_barrier_copies);  // ds2-nx (2026-11-22)
  options.asyncVariants = Deko3DAsyncVariantsOn();  // ds2-nx (2026-11-19)
  options.asyncSkip = Deko3DAsyncSkipOn();
  options.tiledCache = Deko3DTiledCacheOn();  // ds2-nx (2026-11-20)
  options.asyncNewestFirst = Deko3DAsyncNewestFirstOn();
  // The uam thread on the background compile core, below the game's threads (2026-10-18).
  options.compileCore = Deko3DCompileCore();
  options.compilePriority = Deko3DCompilePriority();
  options.compileLendDrawOnly = REXCVAR_GET(banjo_deko3d_compile_lend_draw_only);  // the base's port 591
  plume::Deko3DSetOptions(options);
  LoadCache();
  if (ds2::const_fold::On()) plume::SetDeko3DSourceFold(&ds2::const_fold::Apply);  // ds2-nx (2026-12-02)
  plume::SetDeko3DShaderCache(
      [](uint64_t key, std::vector<uint8_t> &dksh) {
        DkshCache &c = g_cache;
        std::lock_guard<std::mutex> lock(c.mutex);
        auto it = c.index.find(key);
        if (it == c.index.end() || !c.file) {
          c.misses++;
          return false;
        }
        dksh.resize(it->second.second);
        uint32_t magic = 0;
        if (std::fseek(c.file, it->second.first, SEEK_SET) != 0 ||
            std::fread(dksh.data(), 1, dksh.size(), c.file) != dksh.size() ||
            (std::memcpy(&magic, dksh.data(), sizeof(magic)), magic != kDkshMagic)) {
          c.misses++;
          c.index.erase(it);
          return false;
        }
        c.hits++;
        return true;
      },
      [](uint64_t key, const std::vector<uint8_t> &dksh) { StoreRecord(key, dksh); });
}

std::string Report() {
  const plume::Deko3DStats &st = plume::GetDeko3DStats();
  const uint64_t compiles = st.shaderCompiles;
  return fmt::format("deko3d: {} draws ({} through the address window), {} pipeline binds ({} state binds); uam {} compiles (avg {:.0f} ms, {} failed; "
                     "in the background {} done, {} stages on the generic variant meanwhile, {} skipped, {} upgraded), "
                     "DKSH cache {} hits, {} added; memory: images {} MB, buffers {} MB, code {} KB, commands {} KB; "
                     "barriers: {} primitives, {} fragments, {} full ({} invalidating textures); copy and 2D engines: {} "
                     "buffer copies, {} texture uploads, {} readbacks, {} image copies, {} resolves, {} blits",
                     st.draws.load(), st.windowDraws.load(), st.pipelineBinds.load(), st.stateBinds.load(), compiles,
                     compiles ? double(st.shaderCompileNs.load()) / 1e6 / double(compiles) : 0.0,
                     st.shaderCompileFailures.load(), st.variantBackground.load(), st.variantFallbacks.load(),
                     st.variantSkips.load(), st.variantUpgrades.load(), g_cache.hits, g_cache.added, st.imageBytes.load() >> 20,
                     st.bufferBytes.load() >> 20, st.codeBytes.load() >> 10, st.commandBytes.load() >> 10,
                     st.barriersPrimitives.load(), st.barriersFragments.load(), st.barriersFull.load(),
                     st.barriersImageInvalidate.load(), st.copyBuffer.load(), st.copyUpload.load(), st.copyReadback.load(),
                     st.copyImage.load(), st.copyResolve.load(), st.copyBlit.load());
}

#else

std::unique_ptr<plume::RenderShader> CreateGameShader(plume::RenderDevice *, uint64_t) { return nullptr; }
void InstallShaderCache() {}
PrecompileResult PrecompileVariant(plume::RenderDevice *, bool, const std::string &) { return PrecompileResult::Failed; }
std::string Report() { return {}; }

#endif

size_t MissingGameShaders() {
  Packages &all = Open();
  size_t missing = 0;
  for (size_t i = 0; i < g_shaderCacheEntryCount; ++i)
    missing += Find(all, g_shaderCacheEntries[i].hash).entry ? 0 : 1;
  return missing;
}

void AddRuntimeGlsl(uint64_t hash, bool pixel_shader, std::string glsl, const uint32_t bool_mask[8]) {
  std::lock_guard<std::mutex> lock(g_runtime_mutex);
  RuntimeGlsl &r = g_runtime_glsl[hash];
  r.stage = pixel_shader ? 4 : 0;
  r.glsl = std::move(glsl);
  std::memcpy(r.bool_mask, bool_mask, sizeof(r.bool_mask));
}

bool BoolSpecMask(uint64_t hash, uint32_t mask[8]) {
  const Found found = Find(Open(), hash);
  if (!found.entry) {
    std::lock_guard<std::mutex> lock(g_runtime_mutex);  // opdarkness: translated during play
    auto it = g_runtime_glsl.find(hash);
    if (it == g_runtime_glsl.end())
      return false;
    std::memcpy(mask, it->second.bool_mask, sizeof(it->second.bool_mask));
    return true;
  }
  std::memcpy(mask, found.entry->boolMask, sizeof(found.entry->boolMask));
  return true;
}

void SaveShaderCache() {
  std::lock_guard<std::mutex> lock(g_cache.mutex);
  if (g_cache.file) {
    std::fflush(g_cache.file);
    fsync(fileno(g_cache.file));  // banjo-nx (2026-10-20): to the card, not only to the file system service
  }
}

}  // namespace banjo::renut_gpu::deko3d
