"""Update the build configuration stamp only when flags actually change."""
from pathlib import Path
import sys
path = Path(sys.argv[1])
data = "\n".join(sys.argv[2:]).encode()
if not path.exists() or path.read_bytes() != data:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
