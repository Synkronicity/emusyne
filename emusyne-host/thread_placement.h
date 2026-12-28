#pragma once

// Where an emulated machine's CPU cores run on a host whose own cores come in clusters, each with a last-level cache of its own
// (AMD's core complexes). Emulated cores share memory all the time: on two clusters every line they share crosses between them.
// Each is given a core of its own in one cluster, and the rest of the process the other cores. A host with one cluster, or too
// few cores for that, is left as it is.
namespace thread_placement {
// The calling thread runs emulated core `index` of `count` from now on (index -1: none any more).
void place(int index, unsigned count);
// Whether the machine's hardware threads are to run on a host thread each here where it could also put two on one: a Steam Deck.
bool thread_each();
} // namespace thread_placement
