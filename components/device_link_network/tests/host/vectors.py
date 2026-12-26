"""Pass the current synthetic network contract examples to the C fixture."""

import json
from pathlib import Path
import subprocess
import sys


vectors = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
payload = bytearray()
for name, size in (("state", 22), ("reject", 10), ("time", 13), ("diagnostic", 10),
                   ("connect", 23), ("connected", 10), ("data", 9), ("window_update", 14),
                   ("fin", 6), ("reset", 6), ("error", 7)):
    value = bytes.fromhex(vectors[name])
    if len(value) != size:
        raise ValueError(f"{name} must contain {size} bytes")
    payload.extend(value)
payload.append(len(vectors["invalid"]))
for example in vectors["invalid"]:
    value = bytes.fromhex(example)
    payload.append(len(value))
    payload.extend(value)
sys.exit(subprocess.run(sys.argv[2:], input=payload).returncode)
