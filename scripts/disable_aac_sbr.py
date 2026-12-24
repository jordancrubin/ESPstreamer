"""
PlatformIO pre-script: allow disabling Helix AAC SBR (50.8 KB RAM buffer)
via -DHELIX_NO_AAC_SBR so plain AAC-LC streams (like SWR1 BW 96 kbps AAC)
run comfortably in internal SRAM alongside Wi-Fi + Classic Bluetooth A2DP.
"""
import os

Import("env")  # noqa: F821

libdeps = env.subst("$PROJECT_LIBDEPS_DIR/$PIOENV")  # noqa: F821
cfg = os.path.join(libdeps, "DevLab_LibHelix", "src", "ConfigHelix.h")
if os.path.isfile(cfg):
    txt = open(cfg, "r", encoding="utf-8").read()
    old = "#ifndef ESP8266\n#  define HELIX_FEATURE_AUDIO_CODEC_AAC_SBR\n#endif"
    new = "#if !defined(ESP8266) && !defined(HELIX_NO_AAC_SBR)\n#  define HELIX_FEATURE_AUDIO_CODEC_AAC_SBR\n#endif"
    if old in txt:
        open(cfg, "w", encoding="utf-8").write(txt.replace(old, new))
        print("[disable_aac_sbr] Patched ConfigHelix.h to honor -DHELIX_NO_AAC_SBR")
