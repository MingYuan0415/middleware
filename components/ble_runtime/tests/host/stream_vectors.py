"""Feed the checked-out binary examples to the host stream test at run time."""

import json
from pathlib import Path
import subprocess
import sys


vectors = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
payload = bytearray()
for name, size in (("info", 5), ("open_files", 2), ("open_diagnostics", 2),
                   ("accepted", 20), ("unsupported", 20), ("consumed", 10),
                   ("diagnostic_duplex_10mib", 5)):
    value = bytes.fromhex(vectors[name])
    if len(value) != size:
        raise ValueError(f"{name} must contain {size} bytes")
    payload.extend(value)

sys.exit(subprocess.run(sys.argv[2:], input=payload).returncode)
