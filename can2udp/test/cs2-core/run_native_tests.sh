#!/bin/bash
# Run all tests inside the omega-sdk container (Linux with gcc, python3, zlib
# and the SocketCAN headers). The native tests need Linux; on a Linux host
# just run:  python3 -m unittest discover -v -s test/cs2-core
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)

docker start omega-sdk >/dev/null
tar -C "$ROOT" -cf - src test files | docker exec -i omega-sdk python3 -c '
import os
import subprocess
import sys
import tarfile
import tempfile

with tempfile.TemporaryDirectory(prefix="can2udp-tests-") as root:
    with tarfile.open(fileobj=sys.stdin.buffer, mode="r|") as archive:
        archive.extractall(root)
    env = dict(os.environ, PYTHONPATH=os.path.join(root, "test/cs2-core"))
    command = ["python3", "-m", "unittest"]
    command += (["-v"] + sys.argv[1:] if len(sys.argv) > 1
                else ["discover", "-v", "-s", "test/cs2-core"])
    result = subprocess.run(command, cwd=root, env=env)
    sys.exit(result.returncode)
' "$@"
