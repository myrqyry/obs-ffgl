// Test-only cold dlopen fixture: genuine SDK effect plus slow initialization.
#include <chrono>
#include <thread>
namespace {
struct SlowLoad {
  SlowLoad() { std::this_thread::sleep_for(std::chrono::milliseconds(750)); }
};
SlowLoad slowLoad;
}
