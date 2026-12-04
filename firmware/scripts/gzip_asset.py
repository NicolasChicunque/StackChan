import gzip
import pathlib
import sys


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit("Usage: gzip_asset.py <input> <output.gz>")
    src = pathlib.Path(sys.argv[1])
    dst = pathlib.Path(sys.argv[2])
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(gzip.compress(src.read_bytes(), compresslevel=9, mtime=0))


if __name__ == "__main__":
    main()
