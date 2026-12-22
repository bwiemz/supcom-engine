#include "sim/scm_parser.hpp"
#include "sim/flight_math.hpp"
#include "sim/pose.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

#include <spdlog/spdlog.h>

namespace osc::sim {

namespace {

/// Simple binary reader (same pattern as scmap_parser.cpp).
class BinaryReader {
public:
    BinaryReader(const char* data, size_t size)
        : data_(data), size_(size), pos_(0) {}

    bool has_remaining(size_t bytes) const { return pos_ <= size_ && bytes <= size_ - pos_; }
    size_t position() const { return pos_; }

    u32 read_u32() {
        u32 val;
        std::memcpy(&val, data_ + pos_, 4);
        pos_ += 4;
        return val;
    }

    i32 read_i32() {
        i32 val;
        std::memcpy(&val, data_ + pos_, 4);
        pos_ += 4;
        return val;
    }

    f32 read_f32() {
        f32 val;
        std::memcpy(&val, data_ + pos_, 4);
        pos_ += 4;
        return val;
    }

    void skip(size_t bytes) { pos_ += bytes; }

    void seek(size_t offset) { pos_ = offset; }

    /// Read a block of null-terminated strings, splitting on '\0'.
    /// Keeps empty strings to preserve index alignment with bone entries.
    /// Strips only the trailing empty entry (matching Python: split(b'\0')[:-1]).
    std::vector<std::string> read_cstring_block(size_t length) {
        std::vector<std::string> result;
        std::string current;
        for (size_t i = 0; i < length && pos_ + i < size_; i++) {
            char c = data_[pos_ + i];
            if (c == '\0') {
                result.push_back(std::move(current));
                current.clear();
            } else {
                current.push_back(c);
            }
        }
        // Strip trailing empty entry (the block ends with \0 producing one
        // extra empty entry)
        if (!result.empty() && result.back().empty()) {
            result.pop_back();
        }
        pos_ += length;
        return result;
    }

private:
    const char* data_;
    size_t size_;
    size_t pos_;
};

} // anonymous namespace

std::optional<BoneData> parse_scm_bones(const std::vector<char>& file_data) {
    if (file_data.size() < 48) {
        spdlog::debug("SCM: file too small ({} bytes)", file_data.size());
        return std::nullopt;
    }

    BinaryReader reader(file_data.data(), file_data.size());

    // --- Header (48 bytes): '4s11I' ---
    // Magic "MODL"
    char magic[4];
    std::memcpy(magic, file_data.data(), 4);
    reader.skip(4);
    if (magic[0] != 'M' || magic[1] != 'O' || magic[2] != 'D' ||
        magic[3] != 'L') {
        spdlog::debug("SCM: invalid magic");
        return std::nullopt;
    }

    u32 version = reader.read_u32();
    if (version != 5) {
        spdlog::debug("SCM: unsupported version {}", version);
        return std::nullopt;
    }

    u32 bone_offset = reader.read_u32();
    const u32 weighted_bone_count = reader.read_u32();

    // vert_offset .. info_count, then total_bone_count (the last header u32).
    // Vertices skin only to the first `weighted` bones; the rest -- muzzles,
    // attach points, effect bones -- follow them and are what scripts name
    // (Weapon.SetupTurret validates e.g. Right_Arm_Muzzle). Parse them all.
    const u32 vert_offset = reader.read_u32();
    reader.skip(4);
    const u32 vert_count = reader.read_u32();
    reader.skip(4 * 4);
    const u32 total_bone_count = reader.read_u32();
    u32 bone_count = total_bone_count != 0 ? total_bone_count : weighted_bone_count;

    if (bone_count == 0) {
        spdlog::debug("SCM: no bones");
        return std::nullopt;
    }

    // Validate bone_offset is within file
    if (bone_offset >= file_data.size()) {
        spdlog::debug("SCM: bone_offset {} beyond file size {}",
                       bone_offset, file_data.size());
        return std::nullopt;
    }

    // --- Bone names ---
    // Sections are padded (0xC5) to 32-byte boundaries and each starts with
    // a 4-byte tag: after the 48-byte header comes "NAME", then the
    // null-terminated names, then padding and "SKEL" at bone_offset - 4.
    // Names begin right after the NAME tag; reading from the header's end
    // glued padding and tag onto the first name and, when the read started
    // inside the header, shifted every name by three bones.
    size_t name_section_start = reader.position(); // 48
    const size_t names_end = bone_offset >= 4 ? bone_offset - 4 : bone_offset;
    for (size_t i = name_section_start; i + 4 <= names_end; ++i) {
        if (std::memcmp(file_data.data() + i, "NAME", 4) == 0) {
            name_section_start = i + 4;
            break;
        }
    }
    reader.seek(name_section_start);
    const size_t name_section_length =
        names_end > name_section_start ? names_end - name_section_start : 0;
    if (!reader.has_remaining(name_section_length)) {
        spdlog::debug("SCM: name section truncated");
        return std::nullopt;
    }
    auto names = reader.read_cstring_block(name_section_length);

    // --- Bone data (108 bytes each at bone_offset) ---
    // Format: 16f (64B matrix) + 3f (12B pos) + 4f (16B quat) + 4i (16B ints)
    // Total = 108 bytes per bone
    static constexpr size_t BONE_ENTRY_SIZE = 108;
    reader.seek(bone_offset);

    const size_t remaining_bones = file_data.size() - static_cast<size_t>(bone_offset);
    if (static_cast<size_t>(bone_count) > remaining_bones / BONE_ENTRY_SIZE) {
        spdlog::debug("SCM: bone data truncated (need {} bones from offset {}, file size {})",
                      bone_count, bone_offset, file_data.size());
        return std::nullopt;
    }

    BoneData result;
    result.bones.resize(bone_count);

    for (u32 i = 0; i < bone_count; i++) {
        auto& bone = result.bones[i];

        // Bone name from names section (may have fewer names than bones)
        if (i < names.size()) {
            bone.name = names[i];
        } else {
            bone.name = "bone_" + std::to_string(i);
        }

        // 4x4 rest_pose_inverse matrix (64 bytes). Direct3D's row-major
        // layout for row vectors, with the translation last: in memory that
        // is our column-major layout for column vectors, so it reads as is.
        for (auto& v : bone.inverse_bind_pose) v = reader.read_f32();

        // Position relative to parent (3 floats)
        bone.local_position.x = reader.read_f32();
        bone.local_position.y = reader.read_f32();
        bone.local_position.z = reader.read_f32();

        // Rotation relative to parent, stored (w, x, y, z) as in SCA files.
        bone.local_rotation.w = reader.read_f32();
        bone.local_rotation.x = reader.read_f32();
        bone.local_rotation.y = reader.read_f32();
        bone.local_rotation.z = reader.read_f32();

        // Name offset (names come from the name block in order), then the
        // parent bone index (-1 = root), then two reserved ints.
        reader.skip(4);
        bone.parent_index = reader.read_i32();
        reader.skip(8);

        const auto& m = bone.inverse_bind_pose;
        const f32 rows[3][3] = {{m[0], m[4], m[8]}, {m[1], m[5], m[9]}, {m[2], m[6], m[10]}};
        bone.inverse_bind = {{m[12], m[13], m[14]}, matrix_rows_to_quat_canonical(rows)};
    }

    // Build name_to_index map (lowercase keys for case-insensitive lookup)
    for (i32 i = 0; i < static_cast<i32>(result.bones.size()); i++) {
        std::string lower = result.bones[i].name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        result.name_to_index[lower] = i;
    }

    // Sanitize parent indices: out-of-range parents and self/cyclic parent
    // chains are broken to -1 (root) so downstream walks (e.g. Unit::aims_alone)
    // always terminate.
    for (u32 i = 0; i < bone_count; i++) {
        i32 p = result.bones[i].parent_index;
        if (p < 0 || p >= static_cast<i32>(bone_count) || p == static_cast<i32>(i)) {
            result.bones[i].parent_index = -1;
        }
    }
    for (u32 i = 0; i < bone_count; i++) {
        i32 cur = result.bones[i].parent_index;
        for (u32 steps = 0; cur >= 0; ++steps) {
            if (cur == static_cast<i32>(i) || steps >= bone_count) {
                result.bones[i].parent_index = -1;
                break;
            }
            cur = result.bones[static_cast<size_t>(cur)].parent_index;
        }
    }

    // Pre-compute world positions and rotations by walking parent chain.
    // Bones are stored such that parent_index < current index (parents come
    // first), so a single forward pass suffices.
    for (u32 i = 0; i < bone_count; i++) {
        auto& bone = result.bones[i];
        if (bone.parent_index < 0 ||
            bone.parent_index >= static_cast<i32>(bone_count)) {
            // Root bone: world = local
            bone.world_position = bone.local_position;
            bone.world_rotation = bone.local_rotation;
        } else {
            auto& parent = result.bones[bone.parent_index];
            // Accumulate rotation: world_rot = parent_world_rot * local_rot
            bone.world_rotation = quat_multiply(parent.world_rotation,
                                                 bone.local_rotation);
            // World position = parent world pos + rotate(local_pos,
            // parent_accumulated_rotation)
            auto rotated = quat_rotate(parent.world_rotation,
                                        bone.local_position);
            bone.world_position = {
                parent.world_position.x + rotated.x,
                parent.world_position.y + rotated.y,
                parent.world_position.z + rotated.z};
        }
    }

    static constexpr size_t kVertexSize = 68;
    if (vert_count > 0 && static_cast<size_t>(vert_offset) <= file_data.size() &&
        static_cast<size_t>(vert_count) <=
            (file_data.size() - static_cast<size_t>(vert_offset)) / kVertexSize) {
        reader.seek(vert_offset);
        MeshBounds box;
        bool bones_boxed = true;
        for (u32 i = 0; i < vert_count; ++i) {
            const Vector3 p{reader.read_f32(), reader.read_f32(), reader.read_f32()};
            reader.skip(kVertexSize - 16);
            const auto skinned = static_cast<u8>(file_data[reader.position()]);
            reader.skip(4);
            if (i == 0) {
                box = {p, p};
            }
            box.lo = {std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
            box.hi = {std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
            if (skinned >= bone_count) {
                bones_boxed = false;
            }
            if (!bones_boxed) {
                continue;
            }
            const BonePose& own = result.bones[skinned].inverse_bind;
            const Vector3 turned = mult_quad_vec(own.rotation, p);
            const Vector3 at{own.position.x + turned.x, own.position.y + turned.y,
                             own.position.z + turned.z};
            MeshBounds& b = result.bones[skinned].box;
            b.lo = {std::min(b.lo.x, at.x), std::min(b.lo.y, at.y), std::min(b.lo.z, at.z)};
            b.hi = {std::max(b.hi.x, at.x), std::max(b.hi.y, at.y), std::max(b.hi.z, at.z)};
        }
        result.mesh_bounds = box;
    }

    spdlog::debug("SCM: parsed {} bones", bone_count);
    return result;
}

std::optional<SCMMesh> parse_scm_mesh(const std::vector<char>& file_data) {
    if (file_data.size() < 48) {
        spdlog::debug("SCM mesh: file too small ({} bytes)", file_data.size());
        return std::nullopt;
    }

    BinaryReader reader(file_data.data(), file_data.size());

    // --- Header (48 bytes): '4s11I' ---
    char magic[4];
    std::memcpy(magic, file_data.data(), 4);
    reader.skip(4);
    if (magic[0] != 'M' || magic[1] != 'O' || magic[2] != 'D' ||
        magic[3] != 'L') {
        spdlog::debug("SCM mesh: invalid magic");
        return std::nullopt;
    }

    u32 version = reader.read_u32();
    if (version != 5) {
        spdlog::debug("SCM mesh: unsupported version {}", version);
        return std::nullopt;
    }

    // Header fields: bone_offset, bone_count, vert_offset, extra_vert_offset,
    //                vert_count, index_offset, index_count, info_offset,
    //                info_count, total_bone_count
    reader.skip(4); // bone_offset
    u32 bone_count = reader.read_u32();
    u32 vert_offset = reader.read_u32();
    reader.skip(4); // extra_vert_offset
    u32 vert_count = reader.read_u32();
    u32 index_offset = reader.read_u32();
    u32 index_count = reader.read_u32();
    // Skip remaining: info_offset, info_count, total_bone_count
    // reader is now at byte 48

    if (vert_count == 0 || index_count == 0) {
        spdlog::debug("SCM mesh: no vertices or indices");
        return std::nullopt;
    }

    // --- Vertices (68 bytes each) ---
    // Layout: 3f pos, 3f normal, 3f tangent, 3f binormal, 2f uv1, 2f uv2, 4B bone
    // (faf-re's SScmVertex; the files agree: the second vector is the faces'
    // normal, the third runs along u and the fourth along v).
    static constexpr size_t VERT_SIZE = 68;
    if (static_cast<size_t>(vert_offset) > file_data.size() ||
        static_cast<size_t>(vert_count) >
            (file_data.size() - static_cast<size_t>(vert_offset)) / VERT_SIZE) {
        spdlog::debug("SCM mesh: vertex data truncated");
        return std::nullopt;
    }

    SCMMesh mesh;
    mesh.vertices.resize(vert_count);
    reader.seek(vert_offset);

    for (u32 i = 0; i < vert_count; i++) {
        auto& v = mesh.vertices[i];
        // Position (3 floats)
        v.px = reader.read_f32();
        v.py = reader.read_f32();
        v.pz = reader.read_f32();
        // Normal, tangent, binormal (3 floats each)
        v.nx = reader.read_f32();
        v.ny = reader.read_f32();
        v.nz = reader.read_f32();
        v.tx = reader.read_f32();
        v.ty = reader.read_f32();
        v.tz = reader.read_f32();
        v.bx = reader.read_f32();
        v.by = reader.read_f32();
        v.bz = reader.read_f32();
        // UV1 (2 floats)
        v.u = reader.read_f32();
        v.v = reader.read_f32();
        // Skip UV2 (2 floats = 8 bytes)
        reader.skip(8);
        // Bone indices (4 bytes — up to 4 bone influences per vertex)
        std::memcpy(v.bone_indices, file_data.data() + reader.position(), 4);
        reader.skip(4);
        // Clamp bone indices to valid range to prevent GPU SSBO out-of-bounds
        u8 max_bone = bone_count > 0 ? static_cast<u8>(bone_count - 1) : 0;
        for (int bi = 0; bi < 4; bi++)
            if (v.bone_indices[bi] > max_bone) v.bone_indices[bi] = max_bone;
        // Rigid: FA's vertex shaders skin by the first bone alone
        // (ComputeWorldMatrix(anim.y + boneIndex[0], ...)). Half of retail's
        // vertices name a bone and three zeros, [b, 0, 0, 0]; a quarter each
        // moved them three quarters with the root (M211h).
        v.bone_weights[0] = 1.0f;
        v.bone_weights[1] = 0.0f;
        v.bone_weights[2] = 0.0f;
        v.bone_weights[3] = 0.0f;
    }

    // --- Indices (6 bytes per triangle = 3 × u16) ---
    // index_count is the total number of indices (not triangles)
    static constexpr size_t INDEX_SIZE = 2; // u16 per index
    if (static_cast<size_t>(index_offset) > file_data.size() ||
        static_cast<size_t>(index_count) >
            (file_data.size() - static_cast<size_t>(index_offset)) / INDEX_SIZE) {
        spdlog::debug("SCM mesh: index data truncated");
        return std::nullopt;
    }

    mesh.indices.resize(index_count);
    reader.seek(index_offset);

    for (u32 i = 0; i < index_count; i++) {
        u16 idx;
        std::memcpy(&idx, file_data.data() + reader.position(), 2);
        reader.skip(2);
        if (static_cast<u32>(idx) >= vert_count) {
            spdlog::debug("SCM mesh: index {} out of bounds (vert_count={})", idx, vert_count);
            return std::nullopt;
        }
        mesh.indices[i] = static_cast<u32>(idx);
    }

    spdlog::debug("SCM mesh: parsed {} vertices, {} indices ({} triangles)",
                   vert_count, index_count, index_count / 3);
    return mesh;
}

} // namespace osc::sim
