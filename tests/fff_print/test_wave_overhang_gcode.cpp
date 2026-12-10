#include <catch2/catch_all.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

#include <cmath>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

// A 20 mm wide block whose front face leans out 80 degrees from vertical, so every layer
// overhangs the one below by about 1 mm and gets several wave paths.
static TriangleMesh leaning_block_80deg()
{
    const float width  = 20.f;
    const float height = 6.f;
    const float base   = 10.f;
    const float out    = height * float(std::tan(80. * M_PI / 180.));
    // Profile in the YZ plane: back wall at y = 0, underside leaning out, flat top.
    const std::vector<std::pair<float, float>> profile = { { 0.f, 0.f }, { base, 0.f }, { base + out, height }, { 0.f, height } };
    std::vector<Vec3f> vertices;
    for (float x : { 0.f, width })
        for (const auto &[y, z] : profile)
            vertices.emplace_back(x, y, z);
    std::vector<Vec3i32> faces = {
        { 0, 2, 1 }, { 0, 3, 2 },  // x = 0 side
        { 4, 5, 6 }, { 4, 6, 7 },  // x = width side
    };
    for (int i = 0; i < 4; ++i) {
        const int j = (i + 1) % 4;
        faces.push_back({ i, j, 4 + j });
        faces.push_back({ i, 4 + j, 4 + i });
    }
    return TriangleMesh(vertices, faces);
}

static bool is_extrusion_move(const std::string &line)
{
    if (line.rfind("G1 ", 0) != 0)
        return false;
    const std::string code = line.substr(0, line.find(';'));
    const size_t      e    = code.find(" E");
    if (e == std::string::npos || (code.find(" X") == std::string::npos && code.find(" Y") == std::string::npos))
        return false;
    return std::stod(code.substr(e + 2)) > 0.;
}

// Issue #96: every wave path used to get its own fan override, so two M106 went around each
// short wave line (about a thousand per wave layer). That flood overflowed the move queue of
// some Klipper firmwares (Flashforge Adventurer 5M: "E0017 Move queue overflow").
TEST_CASE("Wave fan override spans a run of wave paths", "[WaveOverhangs][GCode]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "gcode_flavor",                 "klipper" },
        { "layer_height",                 0.2 },
        { "initial_layer_print_height",   0.2 },
        { "wall_loops",                   2 },
        { "sparse_infill_density",        "15%" },
        { "skirt_loops",                  0 },
        { "brim_type",                    "no_brim" },
        { "enable_support",               0 },
        { "close_fan_the_first_x_layers", 1 },
        { "fan_min_speed",                40 },
        { "fan_max_speed",                40 },
        { "enable_overhang_bridge_fan",   0 },
        { "wave_overhangs",               1 },
        { "wave_overhang_debug_gcode",    1 },
        { "wave_overhang_fan_speed",      100 },
        { "wave_overhang_nozzle_temp",    0 },
    });
    // Options copied from the static defaults carry no enum key map, so the config block at the end of
    // the G-code would crash serializing them. Recreate them from their definitions, keeping the values.
    for (const std::string &key : config.keys()) {
        const ConfigOption *opt = config.option(key);
        if (opt == nullptr || opt->type() != coEnums)
            continue;
        ConfigOption *fresh = print_config_def.get(key)->create_default_option();
        fresh->set(opt);
        config.set_key_value(key, fresh);
    }
    // Place the object by hand: the arrange step of Test::init_print does not run in this fork.
    Model        model;
    ModelObject *object = model.add_object();
    object->name = "leaning_block.stl";
    object->add_volume(leaning_block_80deg());
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    Print print;
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.validate();
    const std::string gcode = Slic3r::Test::gcode(print);
    REQUIRE(! gcode.empty());

    // Walk the G-code. A wave run is a sequence of wave paths without a regular extrusion between them.
    std::istringstream in(gcode);
    std::string        line;
    bool   in_wave_path          = false;
    bool   extruded_since_wave   = true;  // a regular extrusion happened since the last wave path ended
    int    wave_paths            = 0;
    int    wave_runs             = 0;
    int    joined_wave_paths     = 0;     // wave paths that directly follow another wave path
    int    fan_cmds_inside_runs  = 0;     // M106 between two wave paths of the same run
    int    wave_fan_on           = 0;     // M106 S255
    int    unrestored_runs       = 0;     // regular extrusion printed while the wave fan was still on
    int    fan_since_wave_end    = 0;
    bool   wave_fan_active       = false;
    while (std::getline(in, line)) {
        if (line.rfind(";LAYER_CHANGE", 0) == 0) {
            // The scope is closed at every layer end, so a run never spans two layers.
            extruded_since_wave = true;
            continue;
        }
        if (line.rfind("; WAVE_OVERHANG_START", 0) == 0) {
            ++wave_paths;
            if (extruded_since_wave)
                ++wave_runs;
            else {
                ++joined_wave_paths;
                fan_cmds_inside_runs += fan_since_wave_end;
            }
            in_wave_path = true;
            continue;
        }
        if (line.rfind("; WAVE_OVERHANG_END", 0) == 0) {
            in_wave_path        = false;
            extruded_since_wave = false;
            fan_since_wave_end  = 0;
            continue;
        }
        if (line.rfind("M106", 0) == 0) {
            const bool full = line.find(" S255") != std::string::npos;
            if (full)
                ++wave_fan_on;
            wave_fan_active = full;
            if (! in_wave_path)
                ++fan_since_wave_end;
            continue;
        }
        if (! in_wave_path && is_extrusion_move(line)) {
            if (! extruded_since_wave && wave_fan_active)
                ++unrestored_runs;
            extruded_since_wave = true;
        }
    }

    INFO("wave paths " << wave_paths << ", runs " << wave_runs << ", joined " << joined_wave_paths);
    // The model must produce runs of several wave paths, or the test proves nothing.
    REQUIRE(wave_paths > 10);
    REQUIRE(joined_wave_paths > 0);
    // No fan command between two wave paths of one run: the override stays on.
    CHECK(fan_cmds_inside_runs == 0);
    // The override is switched on once per run, not once per path.
    CHECK(wave_fan_on <= wave_runs);
    // And it is switched off again before the next regular extrusion.
    CHECK(unrestored_runs == 0);
}
