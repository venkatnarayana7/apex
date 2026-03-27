from __future__ import annotations

import importlib.util
import io
import lzma
import subprocess
import sys
import time
import urllib.request
import zipfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SRC_DIR = ROOT / "src"
DATA_PATH = ROOT / "data" / "samples" / "pride_and_prejudice.txt"
BUILD_DIR = ROOT / "benchmarks" / ".build"
BUILD_LIB = BUILD_DIR / "lib"
BUILD_TEMP = BUILD_DIR / "temp"
GUTENBERG_URL = "https://www.gutenberg.org/files/1342/1342-0.txt"


def ensure_zstandard():
    try:
        import zstandard  # type: ignore
    except ImportError:
        subprocess.run(
            [sys.executable, "-m", "pip", "install", "zstandard"],
            check=True,
            cwd=str(ROOT),
        )
        import zstandard  # type: ignore
    return zstandard


def ensure_sample() -> Path:
    DATA_PATH.parent.mkdir(parents=True, exist_ok=True)
    if not DATA_PATH.exists():
        urllib.request.urlretrieve(GUTENBERG_URL, DATA_PATH)
    return DATA_PATH


def build_apex_extension() -> Path:
    BUILD_LIB.mkdir(parents=True, exist_ok=True)
    BUILD_TEMP.mkdir(parents=True, exist_ok=True)
    build_args = [
        str(sys.executable),
        "setup.py",
        "build_ext",
        "--build-lib",
        str(BUILD_LIB),
        "--build-temp",
        str(BUILD_TEMP),
    ]

    if sys.platform == "win32":
        vcvars = find_vcvars64()
        batch_path = BUILD_DIR / "build_ext.cmd"
        batch_path.write_text(
            "@echo off\n"
            f'call "{vcvars}"\n'
            "python setup.py build_ext --build-lib ..\\benchmarks\\.build\\lib --build-temp ..\\benchmarks\\.build\\temp\n",
            encoding="utf-8",
        )
        subprocess.run(
            [str(batch_path)],
            check=True,
            cwd=str(SRC_DIR),
        )
    else:
        subprocess.run(
            build_args,
            check=True,
            cwd=str(SRC_DIR),
        )

    candidates = list(BUILD_LIB.glob("apex_core*.pyd")) + list(BUILD_LIB.glob("apex_core*.so"))
    if not candidates:
        raise FileNotFoundError("Could not locate built apex_core extension")
    return candidates[0]


def find_vcvars64() -> Path:
    candidates = [
        Path(r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"),
        Path(r"C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"),
        Path(r"C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"),
        Path(r"C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"),
    ]
    for candidate in candidates:
        if candidate.exists():
            return candidate
    raise FileNotFoundError("Could not locate vcvars64.bat. Install Visual Studio Build Tools or edit benchmarks/bench.py.")


def load_apex_module():
    module_path = build_apex_extension()
    spec = importlib.util.spec_from_file_location("apex_core", module_path)
    if spec is None or spec.loader is None:
        raise ImportError(f"Unable to load apex_core from {module_path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def bench_apex(apex_core, data: bytes) -> dict[str, float | int | str]:
    start = time.perf_counter()
    compressed = apex_core.compress(data)
    mid = time.perf_counter()
    restored = apex_core.decompress(compressed)
    end = time.perf_counter()

    if restored != data:
        raise RuntimeError("APEX round trip failed")

    return {
        "name": "APEX",
        "compressed_size": len(compressed),
        "ratio": len(compressed) / len(data),
        "compress_speed_mb_s": len(data) / 1_000_000 / (mid - start),
        "decompress_speed_mb_s": len(data) / 1_000_000 / (end - mid),
    }


def bench_zip(data: bytes) -> dict[str, float | int | str]:
    start = time.perf_counter()
    buffer = io.BytesIO()
    info = zipfile.ZipInfo("sample.txt")
    info.date_time = (2026, 1, 1, 0, 0, 0)
    info.compress_type = zipfile.ZIP_DEFLATED
    with zipfile.ZipFile(buffer, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        archive.writestr(info, data)
    compressed = buffer.getvalue()
    end = time.perf_counter()
    return {
        "name": "ZIP",
        "compressed_size": len(compressed),
        "ratio": len(compressed) / len(data),
        "compress_speed_mb_s": len(data) / 1_000_000 / (end - start),
    }


def bench_zstd(data: bytes, level: int, zstandard) -> dict[str, float | int | str]:
    compressor = zstandard.ZstdCompressor(level=level)
    start = time.perf_counter()
    compressed = compressor.compress(data)
    end = time.perf_counter()
    return {
        "name": f"ZSTD {level}",
        "compressed_size": len(compressed),
        "ratio": len(compressed) / len(data),
        "compress_speed_mb_s": len(data) / 1_000_000 / (end - start),
    }


def bench_lzma(data: bytes) -> dict[str, float | int | str]:
    start = time.perf_counter()
    compressed = lzma.compress(data, preset=6)
    end = time.perf_counter()
    return {
        "name": "LZMA",
        "compressed_size": len(compressed),
        "ratio": len(compressed) / len(data),
        "compress_speed_mb_s": len(data) / 1_000_000 / (end - start),
    }


def print_table(results: list[dict[str, float | int | str]]) -> None:
    print("| Compressor | Compressed Size | Ratio | Compress Speed (MB/s) |")
    print("|---|---:|---:|---:|")
    for row in results:
        print(
            f"| {row['name']} | {row['compressed_size']:,} | "
            f"{row['ratio']:.4f} | {row['compress_speed_mb_s']:.4f} |"
        )


def main() -> None:
    zstandard = ensure_zstandard()
    apex_core = load_apex_module()
    data_path = ensure_sample()
    data = data_path.read_bytes()

    print(f"Benchmark file: {data_path}")
    print(f"Original size: {len(data):,} bytes")
    print()

    apex = bench_apex(apex_core, data)
    competitors = [
        bench_zip(data),
        bench_zstd(data, 1, zstandard),
        bench_zstd(data, 10, zstandard),
        bench_zstd(data, 19, zstandard),
        bench_lzma(data),
    ]

    results = [apex, *competitors]
    print_table(results)
    print()
    print(
        f"APEX decompression speed: {apex['decompress_speed_mb_s']:.4f} MB/s"
    )
    print("Round trip: verified")


if __name__ == "__main__":
    main()
