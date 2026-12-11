"""Stage the published 0.3.0 package for real mobile PackageReference tests."""

import argparse
import base64
import hashlib
import os
from pathlib import Path
from urllib.request import Request, urlopen

PACKAGE = "FfmpegDownloader.C.0.3.0.nupkg"
# SHA-256 of the public v0.3.0 release asset, also listed in its SHA256SUMS.
SHA256 = "839fcee0e00cd7dd7f3aadc20d159283e187b069d3aed8407931a59662bf2032"
URL = f"https://nuget.pkg.github.com/IIeTp/download/ffmpegdownloader.c/0.3.0/{PACKAGE.lower()}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--feed", type=Path, required=True)
    options = parser.parse_args()
    token = os.environ.get("GH_TOKEN")
    if not token:
        parser.error("GH_TOKEN with read access to GitHub Packages is required")
    user = os.environ.get("GITHUB_ACTOR", "IIeTp")
    auth = base64.b64encode(f"{user}:{token}".encode()).decode("ascii")
    request = Request(URL)
    # Do not forward the registry credential if GitHub redirects the download.
    request.add_unredirected_header("Authorization", f"Basic {auth}")
    with urlopen(request, timeout=60) as response:
        package = response.read()
    digest = hashlib.sha256(package).hexdigest()
    if digest != SHA256:
        raise ValueError(f"{PACKAGE} does not match the v0.3.0 release asset: {digest}")
    options.feed.mkdir(parents=True, exist_ok=True)
    (options.feed / PACKAGE).write_bytes(package)
    print(f"Downloaded published {PACKAGE} from GitHub Packages: SHA-256 {digest}", flush=True)


if __name__ == "__main__":
    main()
