#pragma once

#include <array>

namespace kart {

enum class SearchBoostEvent { Mini, Nitro };

struct SearchTickProbe {
  bool ordinarySteering = false;
  int boostCount = 0;
  std::array<SearchBoostEvent, 64> boostEvents;

  void boost(SearchBoostEvent event) {
    if (boostCount < static_cast<int>(boostEvents.size())) boostEvents[boostCount++] = event;
  }
};

// Enabled only by the standalone search build, and only during a diagnostic replay.
extern thread_local SearchTickProbe* searchTickProbe;

}  // namespace kart
