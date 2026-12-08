#pragma once

#include "sim/entity.hpp"

#include <array>
#include <vector>

namespace osc::map {
class Terrain;
}

namespace osc::sim {

class Prop : public Entity {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    bool is_prop() const override { return true; }

    /// Its blueprint is UNTARGETABLE (a deposit's marker): no click picks it.
    bool untargetable = false;
    /// Its blueprint is RECLAIMABLE: a Reclaim order may take it.
    bool reclaimable_category = false;
    bool obstructs_building = false;
    /// Its blueprint's Economy.ReclaimMassMax and ReclaimEnergyMax.
    f32 reclaim_mass_max = 0;
    f32 reclaim_energy_max = 0;

    /// SinkAway: how fast the prop sinks into the ground (units/s, <= 0).
    f32 sink_rate = 0;
    /// Moho's SinkAway.
    void sink_away(f32 rate);

    /// FallDown's motor, Moho's MotorFallDown.
    bool fall_motor = false;
    bool fall_breaks = false;
    f32 fall_direction = 0;
    f32 fall_angle = 0;
    f32 fall_speed = 0;
    f32 fall_size_x = 0;
    /// Moho's FallDown.
    void fall_down(f32 size_x);
    bool has_motor() const { return fall_motor || sink_rate != 0; }
    void whack(f32 nx, f32 nz, f32 force, bool breaks);
    void step_fall(const map::Terrain* terrain);

    /// TryCopyPose's copy of a unit's skinning matrices: a wreck keeps the
    /// pose its unit died in. Empty draws the mesh at rest.
    std::vector<std::array<f32, 16>> pose;
    void set_pose(std::vector<std::array<f32, 16>> next_pose);

    /// Transient snapshot bookkeeping: whether captured in StaticPropTable or
    /// tracked in EntityRegistry::dynamic_prop_ids_.
    bool in_static_snapshot() const { return in_static_snapshot_; }
    void set_in_static_snapshot(bool on) const { in_static_snapshot_ = on; }
    bool in_dynamic_props() const { return in_dynamic_props_; }
    void set_in_dynamic_props(bool on) const { in_dynamic_props_ = on; }

    i32 bounded_priority = 0;
    i32 bounded_tick = 0;
    i32 bounded_handle = -1;

private:
    mutable bool in_static_snapshot_ = false;
    mutable bool in_dynamic_props_ = false;
    // Transient fixed-point cache for Prop::step_fall (cleared on fall_down/whack/sink_away
    // and validated against orientation() bits so script SetOrientation invalidates safely).
    bool fall_settled_ = false;
    Quaternion fall_settled_ori_{};
};

} // namespace osc::sim
