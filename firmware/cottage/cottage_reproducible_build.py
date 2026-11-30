"""Give identical firmware sources stable names in GCC debug information."""
from pathlib import Path
import re

Import("env")

project = Path(env.subst("$PROJECT_DIR")).resolve()
repo = project.parents[1]
framework = Path(env.PioPlatform().get_package_dir("framework-arduinoespressif32")).resolve()
env.AppendUnique(CCFLAGS=[
    f"-fdebug-prefix-map={repo.as_posix()}=/enevina-lite",
    f"-fdebug-prefix-map={framework.as_posix()}=/enevina-sdk/arduino-esp32",
])

# Verify the actual packaged app, not only the ELF or source. Keep the
# publisher's independent capability/channel validation unchanged.
def check_ota_markers(target, source, env):
    header = project / "include" / "cottage_ota_private.hpp"
    if not header.is_file():
        return
    match = re.search(r'^#define\s+COTTAGE_OTA_CHANNEL_MARKER\s+"([^"]+)"',
                      header.read_text(encoding="ascii"), re.MULTILINE)
    if not match:
        raise RuntimeError("Signed OTA channel marker missing in trust header")
    data = Path(str(target[0])).read_bytes()
    markers = (b"ENEVINA_C24_SIGNED_PULL_OTA_CAPABLE_V1",
               match.group(1).encode("ascii"))
    if any(data.count(marker) != 1 for marker in markers):
        raise RuntimeError("Packaged signed OTA capability/channel marker not unique and contiguous")

env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", check_ota_markers)
