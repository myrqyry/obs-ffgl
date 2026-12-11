#include "ffgl_catalog.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <thread>

#include <obs-module.h>

#include <ffgl/FFGL.h>

namespace obsffgl {
namespace {

namespace fs = std::filesystem;

std::mutex g_mutex;
std::vector<CatalogEntry> g_entries;
std::vector<std::string> g_searchPaths;
bool g_scanned = false;

// Exactly one FF_INITIALISE_V2/prototype per cached path. The worker never
// holds its queue mutex across arbitrary guest code or disk I/O.
class LibraryLoader {
 public:
  ~LibraryLoader() { stop(); }

  LibraryRequest request(const std::string& path) {
    if (path.empty()) return {};
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return {};
    auto existing = cache_.find(path);
    if (existing != cache_.end()) return existing->second;
    auto ticket = std::make_shared<LibraryTicket>();
    cache_.emplace(path, ticket);
    queue_.emplace_back(path, ticket);
    if (!worker_.joinable()) worker_ = std::thread([this] { run(); });
    cv_.notify_all();
    return ticket;
  }

  // Properties/catalog may wait; video callbacks must never call this.
  oxbow::FfglLibrary* wait(const LibraryRequest& ticket) {
    if (!ticket) return nullptr;
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [&] { return ticket->complete || stopping_; });
    return ticket->ready.load(std::memory_order_acquire);
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
      queue_.clear();
      cv_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
    // OBS destroys sources before module unload. Cached prototypes are
    // retained until then, not deinitialized by a concurrent catalog scan.
  }

 private:
  void run() {
    for (;;) {
      std::pair<std::string, LibraryRequest> job;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
        if (stopping_) return;
        job = std::move(queue_.front());
        queue_.pop_front();
      }
      std::string error;
      auto library = oxbow::FfglLibrary::open(job.first, error);
      if (library) {
        blog(LOG_INFO, "[obs-ffgl] loaded %s (%s) from %s",
             library->info().name.c_str(), library->info().uniqueId.c_str(), job.first.c_str());
      } else {
        blog(LOG_WARNING, "[obs-ffgl] cannot load %s: %s", job.first.c_str(), error.c_str());
      }
      {
        std::lock_guard<std::mutex> lock(mutex_);
        job.second->owner = std::move(library);
        job.second->ready.store(job.second->owner.get(), std::memory_order_release);
        job.second->complete = true;
      }
      cv_.notify_all();
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::pair<std::string, LibraryRequest>> queue_;
  std::map<std::string, LibraryRequest> cache_;
  bool stopping_ = false;
  std::thread worker_;
};
LibraryLoader g_loader;

std::string home() {
  const char* value = std::getenv("HOME");
  return value != nullptr ? value : std::string();
}

/// On macOS an FFGL plugin is a `.bundle`; so is an OpenFX plugin, and the
/// fleet builds both side by side into the same `build/` directory. `.ofx` is
/// part of the name rather than the extension (`Downpour.ofx.bundle`), so
/// `path.extension()` cannot tell them apart — check the stem.
bool looksLikeFfgl(const fs::path& path) {
#if defined(_WIN32)
  return path.extension() == ".dll";
#elif defined(__linux__)
  return path.extension() == ".so" && fs::path(path.stem()).extension() != ".ofx";
#else
  if (path.extension() != ".bundle") return false;
  return fs::path(path.stem()).extension() != ".ofx";
#endif
}

void addSearchPath(std::vector<std::string>& out, const std::string& path) {
  if (path.empty()) return;
  if (std::find(out.begin(), out.end(), path) != out.end()) return;
  out.push_back(path);
}

std::vector<std::string> buildSearchPaths() {
  std::vector<std::string> paths;

  // The operator's own list first, so it can shadow anything. Colon-separated
  // on Unix, semicolon on Windows, matching what each platform's PATH does —
  // a Windows drive letter contains a colon.
  if (const char* extra = std::getenv("OBS_FFGL_PATH")) {
    const char separator =
#if defined(_WIN32)
        ';';
#else
        ':';
#endif
    std::string value(extra);
    size_t start = 0;
    while (start <= value.size()) {
      const size_t end = value.find(separator, start);
      const size_t stop = end == std::string::npos ? value.size() : end;
      addSearchPath(paths, value.substr(start, stop - start));
      if (end == std::string::npos) break;
      start = end + 1;
    }
  }

  // Where OBS lets a plugin keep its own files. This is the directory the
  // README tells people to drop bundles into, because it is the only one that
  // is unambiguously ours and needs no admin rights.
  if (char* configured = obs_module_config_path("plugins")) {
    addSearchPath(paths, configured);
    bfree(configured);
  }

  const std::string userHome = home();

#if defined(_WIN32)
  if (const char* programFiles = std::getenv("CommonProgramFiles")) {
    addSearchPath(paths, std::string(programFiles) + "\\FreeFrame");
  }
  if (!userHome.empty()) {
    addSearchPath(paths, userHome + "\\Documents\\Resolume Arena\\Extra Effects");
    addSearchPath(paths, userHome + "\\Documents\\Resolume Avenue\\Extra Effects");
  }
#elif defined(__linux__)
  if (!userHome.empty()) {
    addSearchPath(paths, userHome + "/.local/share/FreeFrame");
  }
#else
  // The FreeFrame convention, which is what a plugin's own installer targets.
  if (!userHome.empty()) {
    addSearchPath(paths, userHome + "/Library/Graphics/FreeFrame Plug-Ins");
  }
  addSearchPath(paths, "/Library/Graphics/FreeFrame Plug-Ins");

  // Resolume's, because in practice that is where a VJ's plugins already are,
  // and asking them to keep a second copy for OBS would be a poor trade. Only
  // Arena and Avenue actually scan these — Alley and Wire do not, which is a
  // Resolume fact rather than one of ours.
  if (!userHome.empty()) {
    addSearchPath(paths, userHome + "/Documents/Resolume Arena/Extra Effects");
    addSearchPath(paths, userHome + "/Documents/Resolume Avenue/Extra Effects");
  }
#endif

  return paths;
}

void scanLocked() {
  g_entries.clear();
  g_searchPaths = buildSearchPaths();

  for (const std::string& directory : g_searchPaths) {
    std::error_code ec;
    if (!fs::is_directory(directory, ec)) continue;

    for (const fs::directory_entry& item : fs::directory_iterator(directory, ec)) {
      if (ec) break;
      if (!looksLikeFfgl(item.path())) continue;

      const std::string path = item.path().string();

      // Reuse the same prototype the renderer will use. Opening a second
      // prototype just to probe metadata can deinitialize a live library.
      auto* library = g_loader.wait(g_loader.request(path));
      if (!library) continue;

      const oxbow::FfglInfo& info = library->info();
      CatalogEntry entry;
      entry.path = path;
      entry.name = info.name.empty() ? item.path().stem().string() : info.name;
      entry.uniqueId = info.uniqueId;
      entry.type = info.type;
      entry.isSource = info.type == FF_SOURCE;
      g_entries.push_back(std::move(entry));
    }
  }

  std::sort(g_entries.begin(), g_entries.end(),
            [](const CatalogEntry& a, const CatalogEntry& b) { return a.name < b.name; });

  g_scanned = true;
  blog(LOG_INFO, "[obs-ffgl] catalog: %zu plugin(s) across %zu director%s", g_entries.size(),
       g_searchPaths.size(), g_searchPaths.size() == 1 ? "y" : "ies");
}

}  // namespace

std::vector<CatalogEntry> catalog(bool rescan) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (rescan || !g_scanned) scanLocked();
  return g_entries;
}

std::vector<std::string> searchPaths() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_scanned) scanLocked();
  return g_searchPaths;
}

LibraryRequest requestLibrary(const std::string& path) {
  return g_loader.request(path);
}

void stopLibraryLoader() { g_loader.stop(); }

}  // namespace obsffgl
