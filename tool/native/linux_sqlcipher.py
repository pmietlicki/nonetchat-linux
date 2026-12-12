"""Build the pinned SQLCipher hook inputs against the Linux release baseline."""
from __future__ import annotations

from contextlib import contextmanager
import json
from pathlib import Path, PurePosixPath
import platform
import re
import shutil
import stat
import subprocess
import tempfile
import time
import zipfile

from tool.native.build_linux_recording import copy_source, digest, extract_source, target_arch

SQLCIPHER_COMMIT = '63697beb0fafcb61faa7a3e6fd267036548ab11b'
SQLCIPHER = {
    'archive': 'sqlcipher.zip',
    'url': f'https://codeload.github.com/sqlcipher/sqlcipher/zip/{SQLCIPHER_COMMIT}',
    'sha256': 'b193bf5519f2bf81b724e1b11faebcb2ecc1eaeaf4460777df1422b5a1265001',
    'bytes': 20828861,
}
OPENSSL_VERSION = '3.6.3'
OPENSSL = {
    'archive': 'openssl.tar.gz',
    'url': f'https://github.com/openssl/openssl/releases/download/openssl-{OPENSSL_VERSION}/openssl-{OPENSSL_VERSION}.tar.gz',
    'sha256': '243a86649cf6f23eeb6a2ff2456e09e5d77dd9018a54d3d96b0c6bdd6ba6c7f1',
    'bytes': 54953005,
}
# sqlite3.dart tag sqlite3-3.5.2, tool/build_openssl.dart. Match the hook's
# upstream library selection while linking against the supported glibc.
OPENSSL_OPTIONS = (
    'no-shared', 'no-apps', 'no-docs', 'no-tests', 'no-engine', 'no-module',
    'no-ssl', 'no-tls', 'no-dtls', 'no-comp', 'no-legacy', 'no-fips', 'no-async',
    'no-aria', 'no-bf', 'no-blake2', 'no-camellia', 'no-cast', 'no-chacha',
    'no-cmac', 'no-des', 'no-dh', 'no-dsa', 'no-ec', 'no-ecdh', 'no-ecdsa',
    'no-md4', 'no-mdc2', 'no-ocsp', 'no-poly1305', 'no-rc2', 'no-rc4', 'no-rc5',
    'no-rmd160', 'no-seed', 'no-siphash', 'no-sm2', 'no-sm3', 'no-sm4',
    'no-srp', 'no-ts', 'no-whirlpool',
)
SQLCIPHER_DEFINES = (
    'SQLITE_HAS_CODEC', 'SQLITE_TEMP_STORE=2',
    'SQLITE_EXTRA_INIT=sqlcipher_extra_init',
    'SQLITE_EXTRA_SHUTDOWN=sqlcipher_extra_shutdown',
    'HAVE_USLEEP', 'SQLITE_USE_URI', 'SQLITE_ENABLE_MEMORY_MANAGEMENT',
)
PREBUILT_HOOK = b'hooks:\n  user_defines:\n    sqlite3:\n      source: sqlcipher\n'


def _extract_sqlcipher(archive: Path, output: Path) -> None:
    prefix = f'sqlcipher-{SQLCIPHER_COMMIT}'
    with zipfile.ZipFile(archive) as original:
        entries = {}
        for item in original.infolist():
            name = PurePosixPath(item.filename)
            mode = item.external_attr >> 16
            if (name.is_absolute() or '..' in name.parts or '\\' in item.filename
                    or not name.parts or name.parts[0] != prefix
                    or stat.S_IFMT(mode) not in (0, stat.S_IFDIR, stat.S_IFREG)):
                raise ValueError('Unsafe SQLCipher source archive entry')
            relative = PurePosixPath(*name.parts[1:])
            if relative == PurePosixPath('.') and not item.is_dir():
                raise ValueError('Invalid SQLCipher archive root')
            if relative in entries:
                raise ValueError('Duplicate SQLCipher archive entry')
            entries[relative] = item
        for name in entries:
            if any(p in entries and not entries[p].is_dir() for p in name.parents):
                raise ValueError('SQLCipher source file/ancestor collision')

        output.mkdir(mode=0o700)
        for name, item in entries.items():
            path = output.joinpath(*name.parts)
            if item.is_dir():
                path.mkdir(parents=True, exist_ok=True)
            else:
                path.parent.mkdir(parents=True, exist_ok=True)
                with original.open(item) as source, path.open('xb') as destination:
                    shutil.copyfileobj(source, destination)
                path.chmod(0o755 if item.external_attr >> 16 & 0o111 else 0o644)


def prepare(directory: Path, *, local_sources: Path | None = None,
            architecture: str | None = None) -> tuple[Path, Path]:
    if platform.system() != 'Linux':
        raise ValueError('SQLCipher release sources must be prepared on Linux')
    arch, _ = target_arch(architecture)
    started = time.monotonic()
    for pin in (SQLCIPHER, OPENSSL):
        local = local_sources / pin['archive'] if local_sources is not None else None
        copy_source(pin, directory / pin['archive'], local)
    sqlcipher = directory / 'sqlcipher'
    _extract_sqlcipher(directory / SQLCIPHER['archive'], sqlcipher)
    openssl = directory / 'openssl'
    extract_source(directory / OPENSSL['archive'], openssl, f'openssl-{OPENSSL_VERSION}')

    prefix = directory / 'openssl-prefix'
    build = directory / 'openssl-build'
    build.mkdir()
    subprocess.run([
        str(openssl / 'Configure'), f'linux-{arch}', *OPENSSL_OPTIONS,
        f'--cross-compile-prefix={arch}-linux-gnu-', '--libdir=lib64',
        f'--prefix={prefix}', '-fPIC', '-ffunction-sections',
        '-fdata-sections', '-fvisibility=hidden',
    ], cwd=build, check=True)
    subprocess.run(['make', '-j2', 'build_libs'], cwd=build, check=True)
    subprocess.run(['make', 'install_dev'], cwd=build, check=True)
    subprocess.run(['./configure'], cwd=sqlcipher, check=True)
    subprocess.run(['make', '-j2', 'sqlite3.c'], cwd=sqlcipher, check=True)
    source = sqlcipher / 'sqlite3.c'
    library = prefix / 'lib64/libcrypto.a'
    print(f'SQLCipher sources prepared in {time.monotonic() - started:.1f}s', flush=True)
    print(f'amalgamation sha256={digest(source)}; static crypto sha256={digest(library)}',
          flush=True)
    return source, prefix


def hook(source: Path, openssl: Path) -> bytes:
    return (
        'hooks:\n  user_defines:\n    sqlite3:\n      source: source\n'
        f'      path: {json.dumps(str(source))}\n'
        f'      additional_includes: {json.dumps([str(openssl / "include")])}\n'
        f'      additional_lib_directories: {json.dumps([str(openssl / "lib64")])}\n'
        '      additional_libraries: [crypto]\n'
        '      defines:\n        defines:\n'
        + ''.join(f'          - {name}\n' for name in SQLCIPHER_DEFINES)
    ).encode()


@contextmanager
def linux_release_inputs(root: Path):
    # build-linux already holds an isolated checkout. Keep the generated
    # source override only while this Flutter command reads the workspace.
    architecture = target_arch()
    pubspec = root / 'pubspec.yaml'
    original = pubspec.read_bytes()
    if original.count(PREBUILT_HOOK) != 1:
        raise ValueError('Review the pinned SQLite hook before preparing Linux')
    with tempfile.TemporaryDirectory(prefix='nonetchat-linux-sqlcipher-') as temporary:
        source, openssl = prepare(Path(temporary), architecture=architecture[0])
        replacement = original.replace(PREBUILT_HOOK, hook(source, openssl))
        if pubspec.read_bytes() != original:
            raise RuntimeError('Pubspec changed during SQLCipher source preparation')
        pubspec.write_bytes(replacement)
        try:
            yield architecture
        finally:
            if pubspec.read_bytes() != replacement:
                raise RuntimeError('Pubspec changed while Flutter owned the SQLCipher hook')
            pubspec.write_bytes(original)


def verify_linux_bundle(root: Path, *, configuration: str,
                        architecture: tuple[str, int] | None = None) -> None:
    arch, machine = architecture or target_arch()
    directory, loader = {
        'x86_64': ('x64', 'ld-linux-x86-64.so.2'),
        'aarch64': ('arm64', 'ld-linux-aarch64.so.1'),
    }[arch]
    path = root / f'build/linux/{directory}/{configuration}/bundle/lib/libsqlite3.so'
    # The SQLite hook can emit a shared object without a SONAME.
    with path.open('rb') as source:
        header = source.read(64)
    if (len(header) != 64 or header[:7] != b'\x7fELF\x02\x01\x01' or
            int.from_bytes(header[16:18], 'little') != 3 or
            int.from_bytes(header[18:20], 'little') != machine):
        raise ValueError('Unexpected native library ELF: ' + path.name)
    version = subprocess.check_output(['readelf', '-W', '--version-info', path], text=True)
    requirements = set(re.findall(r'GLIBC_(\d+(?:\.\d+)+)', version))
    if not requirements or max(tuple(map(int, v.split('.'))) for v in requirements) > (2, 34):
        raise ValueError('Linux SQLCipher ABI exceeds the verified glibc baseline')
    needed = subprocess.check_output(['readelf', '-W', '-d', path], text=True)
    dependencies = set(re.findall(r'\(NEEDED\).*\[([^\]]+)\]', needed))
    if ('libc.so.6' not in dependencies or
            dependencies - {'libc.so.6', loader}):
        raise ValueError('Linux SQLCipher has unexpected dynamic dependencies')
    print(f'Linux SQLCipher {path.stat().st_size} bytes sha256={digest(path)}', flush=True)
