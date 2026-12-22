#pragma once

#include "core/types.hpp"

struct lua_State;

namespace osc::sim {

class Prop;
class Unit;
struct Vector3;

/// A prop's OnCollision(unit, nx, ny, nz, depth), as Moho's Sim::DoCollisionsFor calls it.
void call_prop_on_collision(lua_State* L, Prop& prop, const Unit& unit, const Vector3& normal,
                            f32 depth);

} // namespace osc::sim
