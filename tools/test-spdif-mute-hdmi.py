#!/usr/bin/env python3
"""Run the production code of the "Mute HDMI when using S/PDIF" setting on the host.

The ALSA mixer, the settings and the list of outputs are stand-ins. That HDMI is
silent can only be checked on a device.
"""

import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def between(source, start, end):
    position = source.index(start)
    return source[position : source.index(end, position)]


class SpdifMuteHdmi(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        engine = ROOT / "xbmc/cores/AudioEngine"
        sink = (engine / "Sinks/AESinkALSA.cpp").read_text()
        mute = between(
            sink,
            "          const auto settingsComponent = CServiceBroker::GetSettingsComponent();\n"
            "          const bool muteHdmi",
            "          // set codec format for SPDIF-B",
        )
        visible = between(
            (engine / "Engines/ActiveAE/ActiveAE.cpp").read_text(),
            "  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_SPDIFMUTEHDMI)",
            "  else if (settingId == CSettings::SETTING_AUDIOOUTPUT_CHANNELS)",
        ).replace("  else if", "  if", 1)
        cls.directory = tempfile.TemporaryDirectory()
        program = Path(cls.directory.name) / "mute.cpp"
        program.write_text(
            r"""
#include <iostream>
#include <memory>
#include <string>
enum AEDeviceType { AE_DEVTYPE_PCM, AE_DEVTYPE_IEC958, AE_DEVTYPE_HDMI };
enum { LOGINFO, LOGERROR };
enum { AE_CONFIG_FIXED = 1, AE_CONFIG_AUTO, AE_CONFIG_MATCH };
struct CLog { template<class... T> static void Log(int, const char*, T...) {} };
struct CSettings {
  static constexpr auto SETTING_AUDIOOUTPUT_SPDIFMUTEHDMI = "mute";
  static constexpr auto SETTING_AUDIOOUTPUT_AUDIODEVICE = "device";
  static constexpr auto SETTING_AUDIOOUTPUT_PASSTHROUGHDEVICE = "passthroughdevice";
  static constexpr auto SETTING_AUDIOOUTPUT_PASSTHROUGH = "passthrough";
  static constexpr auto SETTING_AUDIOOUTPUT_CONFIG = "config";
  bool mute = false, passthrough = false;
  int config = AE_CONFIG_AUTO;
  std::string device, passthroughdevice;
  bool GetBool(const std::string& id) const { return id == "mute" ? mute : passthrough; }
  int GetInt(const std::string&) const { return config; }
  std::string GetString(const std::string& id) const { return id == "device" ? device : passthroughdevice; }
};
auto settings = std::make_shared<CSettings>();
bool present = true;
struct SettingsComponent { std::shared_ptr<CSettings> GetSettings() { return settings; } };
struct CServiceBroker {
  static SettingsComponent* GetSettingsComponent() { static SettingsComponent s; return present ? &s : nullptr; }
};
AEDeviceType Type(const std::string& name) {
  if (name.find("iec958") != std::string::npos) return AE_DEVTYPE_IEC958;
  return name.find("hdmi") != std::string::npos ? AE_DEVTYPE_HDMI : AE_DEVTYPE_PCM;
}
// The mixer: hasControl stands for a kernel with the switch, muted for its state.
using snd_mixer_elem_t = int;
bool hasControl = true;
int muted = -1, element;
std::string name;
void snd_mixer_selem_id_set_name(int, const char* n) { name = n; }
const char* snd_mixer_selem_id_get_name(int) { return name.c_str(); }
int* snd_mixer_find_selem(int, int) { return hasControl && name == "Audio hdmi-out mute" ? &element : nullptr; }
int snd_mixer_selem_set_playback_switch_all(int*, int value) { muted = value; return 0; }
const char* snd_strerror(int) { return ""; }
void Open(const std::string& device) {
  int handle = 0, sid = 0, err = 0;
  int* elem = nullptr;
  const AEDeviceType devType = Type(device);
"""
            + mute
            + r"""
}
struct Engine {
  struct { AEDeviceType GetDeviceType(const std::string& device) { return Type(device); } } m_sink;
  bool Visible(const std::string& settingId) {
"""
            + visible
            + r"""
    return false;
  }
};
int main(int argc, char** argv) {
  const std::string what = argv[1];
  settings->mute = std::stoi(argv[2]);
  if (what == "open") {
    hasControl = std::stoi(argv[3]);
    present = std::stoi(argv[4]);
    for (int i = 5; i < argc; ++i) { Open(argv[i]); std::cout << muted << " "; }
  } else {
    settings->passthrough = std::stoi(argv[3]);
    settings->device = argv[4];
    settings->passthroughdevice = argv[5];
    settings->config = std::stoi(argv[6]);
    std::cout << Engine().Visible("mute");
  }
}
"""
        )
        cls.binary = Path(cls.directory.name) / "mute"
        subprocess.run(
            ["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", str(program), "-o", str(cls.binary)],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def run_binary(self, *arguments):
        command = [str(self.binary)] + [str(a) for a in arguments]
        return subprocess.check_output(command, text=True).split()

    SPDIF = "ALSA:iec958:CARD=AMLAUGESOUND,DEV=0"
    HDMI = "ALSA:hdmi:CARD=AMLAUGESOUND,DEV=0"
    MULTI = "ALSA:surround71:CARD=AMLAUGESOUND,DEV=0"
    USB = "ALSA:iec958:CARD=Device,DEV=0"

    def test_only_spdif_mutes_and_the_next_output_brings_hdmi_back(self):
        outputs = [self.SPDIF, self.HDMI, self.SPDIF, self.MULTI, self.SPDIF]
        self.assertEqual(self.run_binary("open", 1, 1, 1, *outputs), ["1", "0", "1", "0", "1"])

    def test_off_always_leaves_hdmi_on(self):
        outputs = [self.SPDIF, self.HDMI, self.MULTI]
        self.assertEqual(self.run_binary("open", 0, 1, 1, *outputs), ["0", "0", "0"])

    def test_no_switch_or_no_settings_does_not_mute(self):
        self.assertEqual(self.run_binary("open", 1, 0, 1, self.SPDIF), ["-1"])
        self.assertEqual(self.run_binary("open", 1, 1, 0, self.SPDIF), ["0"])

    def test_shown_only_for_the_spdif_output_of_the_box(self):
        # In fixed mode the engine never passes through, but the setting keeps its value.
        fixed, auto, match = 1, 2, 3
        for passthrough, device, second, shown in (
            (0, self.SPDIF, self.HDMI, (fixed, auto, match)),
            (0, self.HDMI, self.SPDIF, ()),
            (1, self.HDMI, self.SPDIF, (auto, match)),
            (1, self.MULTI, self.SPDIF, (auto, match)),
            (1, self.SPDIF, self.SPDIF, (fixed, auto, match)),
            (1, self.MULTI, self.HDMI, ()),
            (1, self.USB, self.USB, ()),
        ):
            for config in (fixed, auto, match):
                with self.subTest(passthrough=passthrough, device=device, second=second, config=config):
                    self.assertEqual(
                        self.run_binary("visible", 0, passthrough, device, second, config),
                        [str(int(config in shown))],
                    )

    def test_shown_again_after_a_change_of_every_setting_it_depends_on(self):
        settings = ET.parse(ROOT / "system/settings/settings.xml")
        setting = settings.find(".//setting[@id='audiooutput.spdifmutehdmi']")
        conditions = setting.findall("dependencies/dependency[@type='visible']/or/condition")
        self.assertEqual({c.text for c in conditions}, {"audiooutput.spdifmutehdmi"})
        self.assertEqual(
            {c.get("setting") for c in conditions},
            {"audiooutput." + n for n in ("audiodevice", "config", "passthrough", "passthroughdevice")},
        )


if __name__ == "__main__":
    unittest.main()
