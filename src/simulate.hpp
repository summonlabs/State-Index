// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#ifndef STATEINDEX_SIMULATE_HPP
#define STATEINDEX_SIMULATE_HPP

#include <ostream>

namespace stateindex {

// Runs the synthetic multi-node scenarios, each on an index of its own, and
// prints what was observed. Returns 0 when every scenario behaved as it must.
int simulate_distributed(std::ostream& out);

}  // namespace stateindex

#endif  // STATEINDEX_SIMULATE_HPP
