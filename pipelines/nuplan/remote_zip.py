"""Read individual members out of a remote zip archive with HTTP range requests.

The nuPlan splits are published as multi-gigabyte zips on a public S3 bucket.
The converter only needs a handful of log databases and one city's map, so
instead of downloading whole archives it reads the zip central directory and
then fetches just the byte ranges of the members it extracts.
"""

from __future__ import annotations

import io
import shutil
import sys
import urllib.request
import zipfile

NUPLAN_BASE = "https://motional-nuplan.s3.amazonaws.com/public/nuplan-v1.1/"


class HttpRangeFile(io.RawIOBase):
    """A seekable, read-only file object backed by HTTP range requests."""

    def __init__(self, url: str, block: int = 1 << 20):
        self.url = url
        self.pos = 0
        self.block = block
        req = urllib.request.Request(url, method="HEAD")
        with urllib.request.urlopen(req, timeout=60) as r:
            self.size = int(r.headers["Content-Length"])
        self._cache_start = -1
        self._cache = b""

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def tell(self) -> int:
        return self.pos

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            self.pos = offset
        elif whence == io.SEEK_CUR:
            self.pos += offset
        else:
            self.pos = self.size + offset
        return self.pos

    def _fetch(self, start: int, end: int) -> bytes:
        req = urllib.request.Request(self.url, headers={"Range": f"bytes={start}-{end - 1}"})
        for attempt in range(5):
            try:
                with urllib.request.urlopen(req, timeout=120) as r:
                    return r.read()
            except OSError:
                if attempt == 4:
                    raise
        return b""

    def read(self, n: int = -1) -> bytes:
        if n < 0:
            n = self.size - self.pos
        n = max(0, min(n, self.size - self.pos))
        if n == 0:
            return b""
        start = self.pos
        cs, cache = self._cache_start, self._cache
        if cs >= 0 and cs <= start and start + n <= cs + len(cache):
            out = cache[start - cs : start - cs + n]
        else:
            fetch_len = max(n, self.block)
            end = min(self.size, start + fetch_len)
            data = self._fetch(start, end)
            self._cache_start, self._cache = start, data
            out = data[:n]
        self.pos += len(out)
        return out

    def readinto(self, b) -> int:
        data = self.read(len(b))
        b[: len(data)] = data
        return len(data)


def open_remote_zip(name: str) -> zipfile.ZipFile:
    return zipfile.ZipFile(HttpRangeFile(NUPLAN_BASE + name))


def extract(zf: zipfile.ZipFile, member: str, dest: str) -> None:
    with zf.open(member) as src, open(dest, "wb") as dst:
        shutil.copyfileobj(src, dst, 8 << 20)


if __name__ == "__main__":
    zf = open_remote_zip(sys.argv[1])
    for info in zf.infolist():
        print(f"{info.file_size / 1e6:10.1f} MB  {info.filename}")
