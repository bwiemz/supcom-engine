#include "sim/command_codec.hpp"

#include <cstring>

namespace osc::sim {

void ByteWriter::u32v(u32 v) {
    for (int i = 0; i < 4; ++i) b_.push_back(static_cast<u8>((v >> (8 * i)) & 0xFF));
}

void ByteWriter::u64v(u64 v) {
    u32v(static_cast<u32>(v));
    u32v(static_cast<u32>(v >> 32));
}

void ByteWriter::f32v(f32 v) {
    u32 bits;
    std::memcpy(&bits, &v, sizeof(bits));
    u32v(bits);
}

void ByteWriter::f64v(f64 v) {
    u64 bits;
    std::memcpy(&bits, &v, sizeof(bits));
    u64v(bits);
}

void ByteWriter::str(const std::string& s) {
    u32v(static_cast<u32>(s.size()));
    b_.insert(b_.end(), s.begin(), s.end());
}

bool ByteReader::need(size_t n) {
    if (!ok_ || n > b_.size() - pos_) ok_ = false;
    return ok_;
}

u8 ByteReader::u8v() {
    return need(1) ? b_[pos_++] : 0;
}

u32 ByteReader::u32v() {
    if (!need(4)) return 0;
    u32 v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<u32>(b_[pos_ + static_cast<size_t>(i)]) << (8 * i);
    pos_ += 4;
    return v;
}

u64 ByteReader::u64v() {
    const u64 lo = u32v();
    const u64 hi = u32v();
    return lo | (hi << 32);
}

f32 ByteReader::f32v() {
    const u32 bits = u32v();
    f32 v;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

f64 ByteReader::f64v() {
    const u64 bits = u64v();
    f64 v;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

std::string ByteReader::str() {
    const u32 len = u32v();
    if (!need(len)) return {};
    std::string s(b_.begin() + static_cast<std::ptrdiff_t>(pos_),
                  b_.begin() + static_cast<std::ptrdiff_t>(pos_ + len));
    pos_ += len;
    return s;
}

namespace {

/// A callback argument: its variant index, then the value.
void write_arg(ByteWriter& w, const SimCallbackArg& value) {
    w.u8v(static_cast<u8>(value.index()));
    if (const auto* s = std::get_if<std::string>(&value)) w.str(*s);
    else if (const auto* n = std::get_if<f64>(&value)) w.f64v(*n);
    else w.u8v(std::get<bool>(value) ? 1 : 0);
}

/// False for an unknown tag (the reader is failed too).
bool read_arg(ByteReader& r, SimCallbackArg& out) {
    switch (r.u8v()) {
    case 0: out = r.str(); return true;
    case 1: out = r.f64v(); return true;
    case 2: out = r.u8v() != 0; return true;
    default: r.fail(); return false;
    }
}

// Before keys (v18) a command carried the engine's number, Moho's id plus one; nothing reused an
// id then, so each was its first generation.
EntityId read_id(ByteReader& r, bool key) {
    if (key) {
        return EntityId(r.u64v());
    }
    const u32 number = r.u32v();
    return number == 0 ? EntityId() : EntityId::of(number - 1, 1);
}

} // namespace

void write_command(ByteWriter& w, const ScheduledCommand& c) {
    w.u32v(c.exec_beat);
    w.u32v(c.source);
    w.u8v(c.clear_existing ? 1 : 0);
    w.u8v(static_cast<u8>(c.command.type));
    w.f32v(c.command.target_pos.x);
    w.f32v(c.command.target_pos.y);
    w.f32v(c.command.target_pos.z);
    w.u64v(c.command.target_id.key());
    w.u32v(c.command.command_id);
    w.str(c.command.blueprint_id);
    w.str(c.command.formation);
    w.u8v(c.command.has_facing ? 1 : 0);
    w.f32v(c.command.facing);
    w.u8v(c.command.form_move ? 1 : 0);
    w.u32v(static_cast<u32>(c.command.unload_ids.size()));
    for (const EntityId id : c.command.unload_ids) {
        w.u64v(id.key());
    }
    w.u8v(c.command.factory ? 1 : 0);
    w.str(c.command.script_args);
    w.u32v(c.command.insert_before);
    w.u8v(c.command.form_attack ? 1 : 0);
    w.u32v(c.command.coordinate_with);
    w.f32v(c.command.orientation.x);
    w.f32v(c.command.orientation.y);
    w.f32v(c.command.orientation.z);
    w.f32v(c.command.orientation.w);
    w.u32v(static_cast<u32>(c.unit_ids.size()));
    for (const EntityId id : c.unit_ids) {
        w.u64v(id.key());
    }

    w.u8v(c.callback ? 1 : 0);
    if (!c.callback) return;
    const SimCallbackEntry& cb = *c.callback;
    w.str(cb.func_name);
    w.u32v(static_cast<u32>(cb.args.size()));
    for (const auto& [key, value] : cb.args) {
        w.str(key);
        write_arg(w, value);
    }
    w.u32v(static_cast<u32>(cb.unit_ids.size()));
    for (const EntityId id : cb.unit_ids) {
        w.u64v(id.key());
    }
    w.u8v(cb.value ? 1 : 0);
    if (cb.value) write_arg(w, *cb.value);
    w.u8v(cb.lua_args ? 1 : 0);
    if (cb.lua_args) {
        w.str(*cb.lua_args);
    }
}

bool read_command(ByteReader& r, ScheduledCommand& c, bool with_callback, bool with_formation,
                  bool with_unload, bool with_factory, bool with_value, bool with_script,
                  bool with_lua_args, bool with_form_move, bool with_keys, bool with_insert,
                  bool with_issue_data) {
    c = ScheduledCommand{};
    c.exec_beat = r.u32v();
    c.source = r.u32v();
    c.clear_existing = r.u8v() != 0;
    c.command.type = static_cast<CommandType>(r.u8v());
    c.command.target_pos.x = r.f32v();
    c.command.target_pos.y = r.f32v();
    c.command.target_pos.z = r.f32v();
    c.command.target_id = read_id(r, with_keys);
    c.command.command_id = r.u32v();
    c.command.blueprint_id = r.str();
    if (with_formation) {
        c.command.formation = r.str();
        c.command.has_facing = r.u8v() != 0;
        c.command.facing = r.f32v();
        if (with_form_move) {
            c.command.form_move = r.u8v() != 0;
        }
    }
    if (with_unload) {
        const u32 unloads = r.u32v();
        for (u32 i = 0; i < unloads && r.ok(); ++i) {
            c.command.unload_ids.push_back(read_id(r, with_keys));
        }
    }
    if (with_factory) c.command.factory = r.u8v() != 0;
    if (with_script) c.command.script_args = r.str();
    if (with_insert) {
        c.command.insert_before = r.u32v();
    }
    if (with_issue_data) {
        c.command.form_attack = r.u8v() != 0;
        c.command.coordinate_with = r.u32v();
        c.command.orientation.x = r.f32v();
        c.command.orientation.y = r.f32v();
        c.command.orientation.z = r.f32v();
        c.command.orientation.w = r.f32v();
    }
    const u32 n = r.u32v();
    for (u32 i = 0; i < n && r.ok(); ++i) {
        c.unit_ids.push_back(read_id(r, with_keys));
    }

    if (!with_callback || r.u8v() == 0) return r.ok();
    SimCallbackEntry cb;
    cb.func_name = r.str();
    const u32 nargs = r.u32v();
    for (u32 i = 0; i < nargs && r.ok(); ++i) {
        std::string key = r.str();
        read_arg(r, cb.args[key]);
    }
    const u32 nunits = r.u32v();
    for (u32 i = 0; i < nunits && r.ok(); ++i) {
        cb.unit_ids.push_back(read_id(r, with_keys));
    }
    if (with_value && r.u8v() != 0) {
        SimCallbackArg value;
        if (read_arg(r, value)) cb.value = std::move(value);
    }
    if (with_lua_args && r.u8v() != 0) {
        cb.lua_args = r.str();
    }
    if (r.ok()) c.callback = std::move(cb);
    return r.ok();
}

} // namespace osc::sim
