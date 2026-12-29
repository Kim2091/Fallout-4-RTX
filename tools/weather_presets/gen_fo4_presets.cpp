// Writes Fallout 4's weather preset files for the Remix runtime's NUMOS weather presets
// (rtx.weather.*, runtime src/dxvk/rtx_render/rtx_numos_weather.h), in the format the runtime saves.
//
// Build against the runtime's NUMOS submodule (CPU library only), e.g. from a VS x64 prompt:
//   cl /std:c++17 /EHsc /O2 /I <runtime>\submodules\numos\include /I <runtime>\submodules\numos\shaders
//      gen_fo4_presets.cpp <runtime>\_Comp64Release\src\dxvk\libnumos.a
//   gen_fo4_presets.exe <output folder>
//
// What it writes:
//   - NUMOS's own presets (exactly as the runtime writes them on first run), with Fallout 4 bindings:
//     the plugin reports "FormID, EditorID, class", and a preset bound to a class covers every weather
//     (modded ones too) that no other preset names;
//   - Glowing Sea and Rad Storm, converted from the plugin's old built-in looks (FO4RemixWeatherPresets.ini
//     seeds: multipliers on the user's settings) to absolute values over NUMOS's defaults.
// After that the files are the user's: edit them in the Remix menu (Sky > Weather) or by hand.

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "numos/settings.h"
#include "numos/weather.h"

namespace {
  namespace fs = std::filesystem;

  size_t fieldSize(numos::SettingType type) {
    switch (type) {
    case numos::SettingType::Bool:  return sizeof(bool);
    case numos::SettingType::Int:   return sizeof(int32_t);
    case numos::SettingType::Uint:  return sizeof(uint32_t);
    case numos::SettingType::Float: return sizeof(float);
    case numos::SettingType::Vec3:  return sizeof(numos::Vector3);
    }
    return 0;
  }

  bool sameField(const numos::Settings& a, const numos::Settings& b, const numos::SettingInfo& info) {
    return std::memcmp(reinterpret_cast<const char*>(&a) + info.offset, reinterpret_cast<const char*>(&b) + info.offset,
                       fieldSize(info.type)) == 0;
  }

  struct Preset {
    std::string name;
    std::vector<std::string> bindings;
    float transitionSeconds = -1.0f;
    numos::Settings values {};
    std::vector<bool> set = std::vector<bool>(numos::settingInfos().size(), false);
    std::string note;
  };

  // Same as the runtime (rtx_numos_weather.cpp numosPresetKeys).
  numos::Settings perturbedWeather() {
    const numos::Settings defaults {};
    numos::WeatherSnapshot w = numos::weatherFromSettings(defaults);
    size_t count = 0;
    const numos::WeatherFieldInfo* fields = numos::weatherFields(count);
    for (size_t i = 0; i < count; ++i) {
      float& v = w.*(fields[i].member);
      v = fields[i].kind == numos::WeatherFieldKind::Flag ? (v != 0.0f ? 0.0f : 1.0f) : v * 1.37f + 0.731f;
    }
    numos::Settings s = defaults;
    numos::applyWeather(w, s);
    return s;
  }

  Preset numosPreset(numos::WeatherPreset which) {
    Preset p;
    p.name = numos::weatherPresetName(which);
    const numos::Settings defaults {};
    const numos::Settings moved = perturbedWeather();
    numos::Settings overDefaults = defaults;
    numos::applyWeather(numos::weatherPreset(which, defaults), overDefaults);
    numos::Settings overMoved = defaults;
    numos::applyWeather(numos::weatherPreset(which, moved), overMoved);
    const auto& infos = numos::settingInfos();
    for (size_t i = 0; i < infos.size(); ++i) {
      const bool isWeather = !sameField(defaults, moved, infos[i]);
      p.set[i] = !sameField(overDefaults, defaults, infos[i]) || (isWeather && sameField(overDefaults, overMoved, infos[i]));
    }
    p.values = overDefaults;
    return p;
  }

  void setKey(Preset& p, const char* key, const std::string& value) {
    const numos::SettingInfo* info = numos::findSetting(key);
    if (info == nullptr || !numos::setSetting(p.values, key, value)) {
      std::fprintf(stderr, "bad key or value: %s = %s\n", key, value.c_str());
      std::exit(1);
    }
    p.set[size_t(info - numos::settingInfos().data())] = true;
  }

  std::string f(float v) {
    char b[64];
    std::snprintf(b, sizeof(b), "%g", v);
    return b;
  }

  std::string v3(float x, float y, float z) {
    return f(x) + ", " + f(y) + ", " + f(z);
  }

  // The plugin's old looks were multipliers on the user's settings; here they multiply NUMOS's defaults.
  // nvdfProfileDepthKm: the old values were set against the old 0.7 km default, so they keep their ratio
  // to it over the new default.
  struct OldLook {
    const char* name;
    std::vector<std::string> bindings;
    float coverage, density, profileDepthKm, cloudTint[3];
    float layer2Offset, layer2Depth, layer2Density, layer2Coverage, layer2Albedo[3];
    float air, airTint[3], haze, aerosolTint[3], aerialCompression, sun, sunTint[3];
    float lightningPerMinute, lightningColor[3];
    const char* note;
  };

  Preset fromOldLook(const OldLook& o) {
    const numos::Settings d {};
    Preset p;
    p.name = o.name;
    p.bindings = o.bindings;
    p.note = o.note;
    setKey(p, "rtx.atmosphere.cloudCoverageMean", f(o.coverage));
    setKey(p, "rtx.atmosphere.cloudDensity", f(d.cloudDensity * o.density));
    setKey(p, "rtx.atmosphere.nvdfProfileDepthKm", f(d.nvdfProfileDepthKm * o.profileDepthKm / 0.7f));
    setKey(p, "rtx.atmosphere.cloudColor", v3(d.cloudColor.x * o.cloudTint[0], d.cloudColor.y * o.cloudTint[1],
                                              d.cloudColor.z * o.cloudTint[2]));
    setKey(p, "rtx.atmosphere.cloudLayer2Enable", "true");
    setKey(p, "rtx.atmosphere.cloudLayer2FollowCamera", "true");
    setKey(p, "rtx.atmosphere.cloudLayer2CameraOffsetMeters", f(o.layer2Offset));
    setKey(p, "rtx.atmosphere.cloudLayer2DepthMeters", f(o.layer2Depth));
    setKey(p, "rtx.atmosphere.cloudLayer2DensityScale", f(o.layer2Density));
    setKey(p, "rtx.atmosphere.cloudLayer2CoverageMean", f(o.layer2Coverage));
    setKey(p, "rtx.atmosphere.cloudLayer2Albedo", v3(o.layer2Albedo[0], o.layer2Albedo[1], o.layer2Albedo[2]));
    setKey(p, "rtx.atmosphere.airDensity", f(d.airDensity * o.air));
    setKey(p, "rtx.atmosphere.airTint", v3(o.airTint[0], o.airTint[1], o.airTint[2]));
    setKey(p, "rtx.atmosphere.aerosolDensity", f(d.aerosolDensity * o.haze));
    setKey(p, "rtx.atmosphere.aerosolTint", v3(o.aerosolTint[0], o.aerosolTint[1], o.aerosolTint[2]));
    setKey(p, "rtx.atmosphere.aerialPerspectiveWorldCompression", f(o.aerialCompression));
    setKey(p, "rtx.atmosphere.sunIlluminance", v3(d.sunIlluminance.x * o.sun * o.sunTint[0],
                                                  d.sunIlluminance.y * o.sun * o.sunTint[1],
                                                  d.sunIlluminance.z * o.sun * o.sunTint[2]));
    setKey(p, "rtx.atmosphere.lightningStrikesPerMinute", f(o.lightningPerMinute));
    if (o.lightningPerMinute > 0.0f) {
      setKey(p, "rtx.atmosphere.lightningColor", v3(o.lightningColor[0], o.lightningColor[1], o.lightningColor[2]));
    }
    return p;
  }

  void save(const Preset& p, const fs::path& dir) {
    std::ostringstream text;
    text << "# NUMOS weather preset \"" << p.name << "\" (dxvk-remix). Edit it here or in the Remix dev menu (Sky > Weather).\n"
         << "# While it shows, exactly the settings listed below override the user's; any rtx.atmosphere.* key may appear.\n"
         << "# weather.bindings: the game weather ids it stands for (rtx.weather.gameWeather), comma separated.\n";
    if (!p.note.empty()) {
      text << "# " << p.note << "\n";
    }
    text << "weather.bindings = ";
    for (size_t i = 0; i < p.bindings.size(); ++i) {
      text << (i ? ", " : "") << p.bindings[i];
    }
    text << "\n";
    if (p.transitionSeconds >= 0.0f) {
      text << "weather.transitionSeconds = " << p.transitionSeconds << "\n";
    }
    text << "\n";
    const auto& infos = numos::settingInfos();
    for (size_t i = 0; i < infos.size(); ++i) {
      if (p.set[i]) {
        text << infos[i].key << " = " << numos::formatSetting(p.values, infos[i]) << "\n";
      }
    }
    std::ofstream out(dir / (p.name + ".conf"), std::ios::binary | std::ios::trunc);
    out << text.str();
    std::printf("wrote %s.conf\n", p.name.c_str());
  }
}

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: gen_fo4_presets <output folder>\n");
    return 1;
  }
  const fs::path dir = argv[1];
  fs::create_directories(dir);

  // NUMOS's presets with Fallout 4 bindings (Fallout4.esm FormIDs and EditorIDs, and the game's classes).
  struct Binding { numos::WeatherPreset preset; std::vector<std::string> ids; };
  const std::vector<Binding> bindings = {
    { numos::WeatherPreset::Clear,        { "0002B52A", "CommonwealthClear", "pleasant" } },
    { numos::WeatherPreset::Fair,         {} },
    { numos::WeatherPreset::PartlyCloudy, { "unclassified" } },
    { numos::WeatherPreset::Cloudy,       { "cloudy" } },
    { numos::WeatherPreset::Overcast,     { "001C8556", "CommonwealthOvercast", "002385FB", "00226448" } },
    { numos::WeatherPreset::Haze,         { "001CC186", "CommonwealthMisty", "001F61A1", "CommonwealthDusty" } },
    { numos::WeatherPreset::Fog,          { "001C3473", "CommonwealthFoggy" } },
    { numos::WeatherPreset::Storm,        { "001CA7E4", "CommonwealthRain", "rainy" } },
    { numos::WeatherPreset::Drizzle,      {} },
    { numos::WeatherPreset::Altostratus,  {} },
  };
  for (const Binding& b : bindings) {
    Preset p = numosPreset(b.preset);
    p.bindings = b.ids;
    if (b.preset == numos::WeatherPreset::Storm) {
      // No blue hole in the storm sky (2026-12-13, compared with the game at Sanctuary).
      setKey(p, "rtx.atmosphere.cloudCoverageMean", "0.97");
      setKey(p, "rtx.atmosphere.cloudLayer2DensityScale", "2");
    }
    save(p, dir);
  }

  // Glowing Sea: an overcast deck, softer cloud bodies, the haze closing in (aerial perspective compressed
  // 4x), a green sky and a dust layer around the player. The dust albedo compounds per scattering order,
  // so the old tint (0.8, 0.9, 0.62) would come out far more saturated: (0.95, 0.9, 0.8) is the start point
  // to A/B. The yellow comes from the sunlight alone. The air tint undoes the blue of air, so air, haze and
  // twilight are grey, and there is no ozone: anything else takes a color out of a low sun, and the sky turned
  // magenta or teal at dawn and dusk (2026-12-29). No clouds and no stars, as in the game.
  // The "snow" class: Fallout 4 flags its Glowing Sea and rad storm weathers so.
  const auto greyAir = [](Preset p, const char* sun, const char* nightGain, bool clouds) {
    setKey(p, "rtx.atmosphere.airDensity", "1");
    setKey(p, "rtx.atmosphere.airTint", "1, 0.43, 0.175");
    setKey(p, "rtx.atmosphere.ozoneDensity", "0");
    setKey(p, "rtx.atmosphere.aerosolDensity", "2");
    setKey(p, "rtx.atmosphere.aerosolTint", "1, 1, 1");
    setKey(p, "rtx.atmosphere.sunIlluminance", sun);
    setKey(p, "rtx.atmosphere.nightGainStops", nightGain);
    setKey(p, "rtx.atmosphere.starGainStops", "-16");
    if (!clouds) {
      setKey(p, "rtx.atmosphere.cloudEnabled", "false");
    }
    return p;
  };
  save(greyAir(fromOldLook({ "Glowing Sea",
    { "000F1033", "CommonwealthGSOvercast", "001BD481", "CommonwealthGSFoggy", "002392A4", "GSFoggyBackup",
      "0024A3C1", "VRWorkshopShared_CommonwealthGSOvercastNoHazard", "snow" },
    0.95f, 1.2f, 1.15f, { 0.85f, 0.95f, 0.7f },
    -30.0f, 60.0f, 4.0f, 0.9f, { 0.95f, 0.9f, 0.8f },
    1.6f, { 1.15f, 0.48f, 0.2f }, 5.0f, { 0.85f, 1.0f, 0.55f }, 4.0f, 1.0f, { 0.9f, 0.94f, 0.57f },
    0.0f, { 0, 0, 0 },
    "Converted from FO4RemixPlugin's built-in Glowing Sea (dust albedo retuned for NUMOS's physical layer 2)." }), "16, 14.8, 9.8", "9.5", false), dir);
  // Rad storm: the same pushed further, with thin clouds (dense ones hid the yellow-green sun) and lightning in the game's yellow-green.
  save(greyAir(fromOldLook({ "Rad Storm",
    { "001C3D5E", "CommonwealthGSRadstorm", "002392A3", "GSRadstormBackup", "00222394", "GSRadstormOld",
      "0024A3C0", "VRWorkshopShared_CommonwealthGSRadstormNoHazard" },
    0.98f, 0.2f, 0.9f, { 0.75f, 0.9f, 0.6f },
    -30.0f, 60.0f, 5.0f, 0.95f, { 0.92f, 0.9f, 0.75f },
    1.8f, { 1.15f, 0.48f, 0.2f }, 7.0f, { 0.8f, 1.0f, 0.5f }, 5.0f, 0.9f, { 0.95f, 1.0f, 0.48f },
    10.0f, { 0.75f, 1.0f, 0.45f },
    "Converted from FO4RemixPlugin's built-in rad storm (dust albedo retuned for NUMOS's physical layer 2)." }), "15.5, 13, 12", "9", true), dir);
  return 0;
}
