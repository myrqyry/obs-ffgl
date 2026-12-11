#pragma once
//
// Which FFGL plugins exist on this machine, and one loaded copy of each.
//
// Two separate jobs that both belong here because they share a cache:
//
//   - **Scanning.** Walk the directories FFGL hosts conventionally use, plus
//     anything the operator adds, and report what is there. This is requested lazily by
//     properties; guest metadata loads run on a separate loader worker.
//   - **Loading.** `oxbow::FfglLibrary` is one dlopen plus one FFGL prototype
//     instance. FFGL's entry point is a single global `plugMain` per loaded
//     module, so a second dlopen of the same bundle would hand back the same
//     module anyway — the cache makes that explicit and lets ten OBS filters
//     share one library. Instances are per-filter; libraries are not.
//
// The split that matters for threading: `open()` never touches GL, so the
// catalog is safe from any thread. `createInstance()` and everything on
// `FfglInstance` need OBS's graphics context current, so they happen on the
// graphics thread inside video_render — never here.

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include <ffgl/ffgl_host.h>

namespace obsffgl {

/// One plugin as the dropdown sees it. Deliberately not holding the library:
/// the worker cache separately owns one prototype per loaded path.
struct CatalogEntry {
  std::string path;
  std::string name;      //!< the plugin's own name, up to 16 chars
  std::string uniqueId;  //!< the 4-character FFGL id
  uint32_t type = 0;     //!< FF_EFFECT or FF_SOURCE
  bool isSource = false;
};

/// Everything found, sorted by name. Cached; pass `rescan` to walk the
/// directories again. Returns a copy so concurrent readers never see mutations.
std::vector<CatalogEntry> catalog(bool rescan = false);

/// The directories that were searched, in order, for the properties dialog to
/// show. A user whose plugin did not appear needs to see where we looked far
/// more than they need another error message.
std::vector<std::string> searchPaths();

// A ticket is owned by the cache until module shutdown. Render reads the
// atomic pointer only; no waiting, filesystem work or library loading.
struct LibraryTicket {
  std::atomic<oxbow::FfglLibrary*> ready{nullptr};
  std::unique_ptr<oxbow::FfglLibrary> owner;
  bool complete = false; // protected by loader mutex
};
using LibraryRequest = std::shared_ptr<LibraryTicket>;
LibraryRequest requestLibrary(const std::string& path);
void stopLibraryLoader();

}  // namespace obsffgl
