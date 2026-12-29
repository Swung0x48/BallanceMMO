// One game recipe for the headless player and tools that load the same files.
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "CKAll.h"
#include "CKNewObjects.h"

namespace bmmo::sim { class headless_engine; }

namespace host_needs {

// A set of needs: or-ed.
enum need : unsigned {
    PICTURE = 1,
    SOUND = 2,
    CAMERA = 4,   // where the camera is and what it looks at
    RANDOM = 8,   // the shared random sequence: every number the scripts draw from the C library's generator, in its turn
};
constexpr unsigned ALL = PICTURE | SOUND | CAMERA | RANDOM;

using Say = std::function<void(const std::string &line)>;

// "picture+camera", "nothing", or a name for a set; no value: not one.
std::optional<unsigned> read(const std::string &text);
// The set as read() takes it, its needs in the order above.
std::string text(unsigned needs);
// With the needs that these bring along, each said with its reason.
unsigned complete(unsigned needs, const Say &say);

enum class Fallback { Interpret, Stitch, Ask };

struct Options {
    unsigned needs = ALL;
    bool hotfixes = true;
    bool random = true;
    bool legacy = false;
    Fallback fallback = Fallback::Interpret;
    bool kernels = false;
    unsigned leave_every = 0, fault_every = 0;
};

// Keep alive through the last load. The composition callback comes after the
// engine finishes its first file. Subsequent callbacks run during each load.
class GameScripts {
public:
    std::string configure(CKContext &context, const Options &options, Say say);
    std::string loaded(CKContext &context, const char *composition = nullptr);

private:
    Options options_;
    Say say_;
    CKNewObjects scripts_{CKCID_BEHAVIOR};
    bool ready_ = false;
    std::function<std::string(CKSTRING)> file_ready_;
};

// The engine owns its load callback and the per-file cursor captured by it.
std::string attach(bmmo::sim::headless_engine &engine, const Options &options, Say say);
std::string before_level(CKContext &context, const Options &options);

std::vector<std::string> lists_out_of_order(CKContext &context);

}  // namespace host_needs
