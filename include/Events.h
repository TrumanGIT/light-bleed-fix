#pragma once

namespace Events {

// Registers the BGSActorCellEvent sink once, when the player singleton exists.
// Returns false and logs why if it cannot be registered yet.
bool EnsureSinkRegistered();

} // namespace Events