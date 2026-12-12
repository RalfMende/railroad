#!/bin/bash
# Run the legacy can2lan integration tests in the existing Linux SDK container.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)

docker start omega-sdk >/dev/null
tar -C "$ROOT" -cf - src test files | docker exec -i omega-sdk python3 -c '
import os
import subprocess
import sys
import tarfile
import tempfile

with tempfile.TemporaryDirectory(prefix="can2lan-tests-") as root:
    with tarfile.open(fileobj=sys.stdin.buffer, mode="r|") as archive:
        archive.extractall(root)
    env = dict(os.environ, PYTHONPATH=os.path.join(root, "test/can2lan"))
    command = ["python3", "-m", "unittest"]
    command += (["-v"] + sys.argv[1:] if len(sys.argv) > 1
                else ["discover", "-v", "-s", "test/can2lan"])
    sys.exit(subprocess.run(command, cwd=root, env=env).returncode)
' "$@"
