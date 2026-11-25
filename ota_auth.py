# Passes the OTA password from include/secrets.h to espota, so it lives in one place.
import re
from pathlib import Path

Import("env")  # noqa: F821  (provided by PlatformIO)

secrets = Path(env.subst("$PROJECT_DIR")) / "include" / "secrets.h"  # noqa: F821
m = re.search(r'#define\s+OTA_PASSWORD\s+"([^"]+)"', secrets.read_text(encoding="utf-8"))
if m:
    env.Append(UPLOAD_FLAGS=["--auth=" + m.group(1)])  # noqa: F821
