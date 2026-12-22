#ifndef PREFETCH_AGENT_REGISTRY_HH
#define PREFETCH_AGENT_REGISTRY_HH
#include "engine0.hh"
#include "engine1.hh"
#include "engine2.hh"

namespace prefetch_agent {
struct Engines
{
    static constexpr unsigned Count = 3;
    static unsigned latency(unsigned slot) {
        switch (slot) {
          case 0: return 1;
          case 1: return 1;
          case 2: return 1;
          default: return 1;
        }
    }
    residual_slot0::Predictor engine0{};
    residual_slot1::Predictor engine1{};
    residual_slot2::Predictor engine2{};
    unsigned access(unsigned slot, const Access &a, Prediction *out, unsigned capacity) {
        switch (slot) {
          case 0: return engine0.access(a, out, capacity);
          case 1: return engine1.access(a, out, capacity);
          case 2: return engine2.access(a, out, capacity);
          default: return 0;
        }
    }
};
}
#endif
