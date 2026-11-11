#!/usr/bin/env python3
"""Build pinned shared LGPL recording codecs in a fresh, private Linux output.

This prepares an SDK/bundle, not an application recorder. It never edits a pub
cache, installs system libraries, loads codecs in Flutter or acquires media.
The adjacent recipe, probe and this script also travel with the exact sources.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import shutil
import stat
import subprocess
import sys
import tarfile
from urllib.request import urlopen

HERE = Path(__file__).resolve().parent
RECIPE_PATH = HERE / 'linux_recording_recipe.json'
PROBE_PATH = HERE / 'linux_recording_probe.cc'
BUNDLE_VERSION = 2


def digest(path: Path) -> str:
    value = hashlib.sha256()
    with path.open('rb') as source:
        for part in iter(lambda: source.read(shutil.COPY_BUFSIZE), b''):
            value.update(part)
    return value.hexdigest()


def write_json(path: Path, value) -> None:
    # Every manifest is new. A caller's existing output is never replaced.
    with path.open('x', encoding='utf-8') as destination:
        json.dump(value, destination, indent=2, ensure_ascii=True)
        destination.write('\n')
        destination.flush()
        os.fsync(destination.fileno())


def copy_verified(source: Path, target: Path) -> None:
    before = digest(source)
    with source.open('rb') as original, target.open('xb') as destination:
        shutil.copyfileobj(original, destination)
    if digest(target) != before or digest(source) != before:
        raise ValueError('Native source/output changed during copy: ' + source.name)


def load_recipe(path: Path = RECIPE_PATH) -> dict:
    recipe = json.loads(path.read_text(encoding='utf-8'))
    if recipe.get('version') != 1 or set(recipe) != {'version', 'ffmpeg', 'vpx'}:
        raise ValueError('Review the native recording recipe version')
    for key in ('ffmpeg', 'vpx'):
        source = recipe[key]
        if (not re.fullmatch(r'[a-f0-9]{64}', source['sha256']) or
                type(source['bytes']) is not int or source['bytes'] <= 0 or
                not source['url'].startswith('https://') or
                Path(source['archive']).name != source['archive']):
            raise ValueError('Invalid pinned source: ' + key)
    required = {'--disable-everything', '--disable-autodetect', '--disable-network',
                '--disable-gpl', '--disable-nonfree', '--enable-shared', '--disable-static'}
    forbidden = {'--enable-gpl', '--enable-nonfree', '--enable-version3'}
    flags = set(recipe['ffmpeg']['configure'])
    if not required <= flags or flags & forbidden:
        raise ValueError('Review the minimal shared LGPL configuration')
    if not {'--enable-shared', '--disable-static'} <= set(recipe['vpx']['configure']):
        raise ValueError('libvpx must remain shared and relinkable')
    return recipe


def copy_source(pin: dict, target: Path, local: Path | None = None) -> None:
    # Exact measured archive size bounds downloads, including a lying HTTP
    # Content-Length. A source change fails instead of using a system codec.
    source = local.open('rb') if local is not None else urlopen(pin['url'], timeout=30)
    with source, target.open('xb') as destination:
        count = 0
        while part := source.read(shutil.COPY_BUFSIZE):
            count += len(part)
            if count > pin['bytes']:
                raise ValueError('Pinned archive length changed: ' + pin['archive'])
            destination.write(part)
        destination.flush()
        os.fsync(destination.fileno())
    if count != pin['bytes'] or digest(target) != pin['sha256']:
        raise ValueError('Pinned archive digest/length changed: ' + pin['archive'])


def extract_source(archive: Path, destination: Path, prefix: str) -> None:
    # Validate the entire inventory before creating anything. Never delegate
    # links, devices, traversal or file/ancestor collisions to extractall().
    with tarfile.open(archive) as source:
        planned: dict[PurePosixPath, tarfile.TarInfo] = {}
        for entry in source.getmembers():
            name = PurePosixPath(entry.name)
            if (name.is_absolute() or '..' in name.parts or '\\' in entry.name or
                    (not entry.isfile() and not entry.isdir())):
                raise ValueError('Unsafe source archive entry: ' + entry.name)
            if prefix:
                if not name.parts or name.parts[0] != prefix:
                    raise ValueError('Unexpected source archive root')
                name = PurePosixPath(*name.parts[1:])
            if name == PurePosixPath('.'):
                if not entry.isdir():
                    raise ValueError('Invalid source archive root')
                continue
            if name in planned:
                raise ValueError('Duplicate source archive entry')
            planned[name] = entry
        for name in planned:
            if any(parent in planned and not planned[parent].isdir() for parent in name.parents):
                raise ValueError('Source archive file/ancestor collision')
    destination.mkdir(mode=0o700)
    # Reopen in forward-only mode. Sorting/extracting TarInfo offsets would
    # repeatedly decompress an XZ archive for backward seeks (quadratic IO).
    # The complete inventory above is still checked before the first write.
    with tarfile.open(archive, 'r|*') as source:
        for entry in source:
            name = PurePosixPath(entry.name)
            if prefix:
                name = PurePosixPath(*name.parts[1:])
            if name == PurePosixPath('.'):
                continue
            expected = planned.get(name)
            if (expected is None or entry.name != expected.name or entry.type != expected.type or
                    entry.size != expected.size or entry.mode != expected.mode):
                raise ValueError('Source archive inventory changed during extraction')
            path = destination.joinpath(*name.parts)
            if entry.isdir():
                path.mkdir(parents=True, exist_ok=True)
            else:
                path.parent.mkdir(parents=True, exist_ok=True)
                stream = source.extractfile(entry)
                if stream is None:
                    raise ValueError('Missing regular source contents')
                with stream, path.open('xb') as output:
                    shutil.copyfileobj(stream, output)
                if path.stat().st_size != entry.size:
                    raise ValueError('Truncated source archive entry')
                path.chmod(0o755 if entry.mode & 0o111 else 0o644)


def executable(name: str) -> Path:
    resolved = shutil.which(name)
    if not resolved:
        raise ValueError('Required native build tool unavailable: ' + name)
    path = Path(resolved).resolve(strict=True)
    # configure/make also use these names internally; do not accept a shell
    # expression as a compiler or assembler. No shell is used by this tool.
    if re.search(r'\s|[;`$<>|&]', str(path)):
        raise ValueError('Use a native tool path without shell metacharacters')
    return path


def target_arch(machine: str | None = None) -> tuple[str, int]:
    machine = machine or platform.machine()
    if machine in ('x86_64', 'AMD64'):
        return 'x86_64', 62
    if machine in ('aarch64', 'arm64'):
        return 'aarch64', 183
    raise ValueError('Unsupported native Linux architecture: ' + machine)


def library_info(path: Path, machine: int, readelf: Path) -> dict:
    with path.open('rb') as source:
        header = source.read(64)
    if (len(header) != 64 or header[:7] != b'\x7fELF\x02\x01\x01' or
            int.from_bytes(header[16:18], 'little') != 3 or
            int.from_bytes(header[18:20], 'little') != machine):
        raise ValueError('Unexpected native library ELF: ' + path.name)
    result = subprocess.run([str(readelf), '-d', str(path)], check=True, capture_output=True, text=True)
    names = re.findall(r'\(SONAME\).*\[([^\]]+)\]', result.stdout)
    if len(names) != 1:
        raise ValueError('Native library SONAME missing')
    return {'soname': names[0], 'needed': re.findall(r'\(NEEDED\).*\[([^\]]+)\]', result.stdout)}


def bundle_libraries(install: Path, destination: Path, recipe: dict, machine: int, readelf: Path) -> dict:
    destination.mkdir()
    metadata = {}
    for pin in (recipe['ffmpeg'], recipe['vpx']):
        for name, major in pin['libraries'].items():
            files = sorted((install / 'lib').glob('lib' + name + '.so*'))
            expected = f'lib{name}.so.{major}'
            if not files or not (install / 'lib' / expected).is_file():
                raise ValueError('Missing installed shared library: ' + expected)
            for path in files:
                target = destination / path.name
                if path.is_symlink():
                    link = os.readlink(path)
                    if (Path(link).name != link or not link.startswith('lib' + name + '.so') or
                            path.resolve().parent != (install / 'lib').resolve()):
                        raise ValueError('Foreign native library link')
                    target.symlink_to(link)
                elif path.is_file():
                    info = library_info(path, machine, readelf)
                    if info['soname'] != expected:
                        raise ValueError('Native library ABI changed')
                    copy_verified(path, target)
                    target.chmod(0o755)
                    metadata[expected] = info
                else:
                    raise ValueError('Unsupported native library entry')
    for info in metadata.values():
        for needed in info['needed']:
            if needed.startswith(('libav', 'libsw', 'libvpx')) and needed not in metadata:
                raise ValueError('Unbundled native codec dependency: ' + needed)
    return metadata


def bundle_headers(install: Path, destination: Path, recipe: dict) -> None:
    """Export the installed SDK, never a source-tree or system-header fallback.

    Inspect the complete tree before creating the destination. The fresh build's
    public headers include generated ABI/version headers, not just upstream .h
    files. They belong to the same inventory as its six shared libraries.
    """
    include = install / 'include'
    roots = {'lib' + name for name in recipe['ffmpeg']['libraries']} | {'vpx'}
    required = {f'lib{name}/{name}.h' for name in recipe['ffmpeg']['libraries']}
    required.add('vpx/vpx_encoder.h')
    if not stat.S_ISDIR(include.lstat().st_mode):
        raise ValueError('Installed SDK headers must be an ordinary directory')
    if {path.name for path in include.iterdir()} != roots:
        raise ValueError('Missing or foreign installed SDK header root')
    planned = {}
    for parent, directories, files in os.walk(include, followlinks=False):
        directory = Path(parent)
        if not stat.S_ISDIR(directory.lstat().st_mode):
            raise ValueError('Foreign installed SDK header directory')
        for name in directories + files:
            if not re.fullmatch(r'[A-Za-z0-9_.-]+', name) or name in ('.', '..'):
                raise ValueError('Invalid installed SDK header name')
            path = directory / name
            mode = path.lstat().st_mode
            if name in directories:
                if not stat.S_ISDIR(mode):
                    raise ValueError('Linked installed SDK header directory')
            elif not stat.S_ISREG(mode) or path.suffix != '.h':
                raise ValueError('Foreign installed SDK header file')
            else:
                planned[path.relative_to(include).as_posix()] = (path, digest(path))
    if not required.issubset(planned):
        raise ValueError('Required installed SDK headers missing')
    destination.mkdir()
    for relative, (source, expected) in sorted(planned.items()):
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        if digest(source) != expected or not stat.S_ISREG(source.lstat().st_mode):
            raise ValueError('Installed SDK header changed before copy')
        copy_verified(source, target)
        target.chmod(0o644)
        if digest(target) != expected:
            raise ValueError('Installed SDK header changed during copy')


def inventory(root: Path) -> dict:
    files = {}
    for path in sorted(root.rglob('*')):
        if path.is_symlink():
            link = os.readlink(path)
            if Path(link).is_absolute() or '..' in Path(link).parts or path.resolve().parent != path.parent:
                raise ValueError('Foreign bundle link')
            files[str(path.relative_to(root))] = {'link': link}
        elif path.is_file():
            files[str(path.relative_to(root))] = {'sha256': digest(path), 'bytes': path.stat().st_size}
        elif not path.is_dir():
            raise ValueError('Unsupported bundle entry')
    return files


class Builder:
    def __init__(self, output: Path, *, recipe: dict | None = None):
        self.recipe = recipe or load_recipe()
        self.inputs = {path.resolve(): digest(path) for path in (Path(__file__), RECIPE_PATH, PROBE_PATH)}
        if re.search(r'\s|[;`$<>|&]', str(output.absolute())):
            raise ValueError('Use a build output path without whitespace or shell metacharacters')
        self.root = output.parent.resolve(strict=True) / output.name
        # No clean/reuse/adoption path: a failed build remains available for
        # diagnosis and cannot overwrite another output on retry.
        self.root.mkdir(mode=0o700)
        self.steps = []
        for directory in ('archives', 'source', 'work', 'install', 'tmp', 'logs', 'bundle'):
            (self.root / directory).mkdir(mode=0o700)

    def run(self, name: str, command: list[str], cwd: Path, env: dict) -> None:
        print(json.dumps({'step': name}), flush=True)
        with (self.root / 'logs' / (name + '.log')).open('x') as log:
            result = subprocess.run(command, cwd=cwd, env=env, stdout=log, stderr=subprocess.STDOUT)
        self.steps.append({'step': name, 'command': command, 'exit': result.returncode})
        write_json(self.root / 'logs' / (name + '.json'), self.steps[-1])
        if result.returncode:
            raise RuntimeError('Native build failed; see ' + str(self.root / 'logs' / (name + '.log')))

    def build(self, *, ffmpeg_archive: Path | None = None, vpx_archive: Path | None = None,
              cc: str = 'cc', cxx: str = 'c++', nasm: str = 'nasm', jobs: int = 2) -> Path:
        if sys.platform != 'linux' or type(jobs) is not int or jobs not in (1, 2):
            raise ValueError('Use native Linux with one or two build jobs')
        arch, machine = target_arch()
        compiler, cpp, make, readelf = (executable(name) for name in (cc, cxx, 'make', 'readelf'))
        assembler = executable(nasm) if arch == 'x86_64' else None
        install = self.root / 'install'
        env = {key: value for key, value in os.environ.items()
               if key in ('PATH', 'HOME', 'USER', 'LOGNAME', 'LANG')}
        tool_dirs = [str(p.parent) for p in (assembler, compiler, cpp) if p is not None]
        env.update(PATH=os.pathsep.join(tool_dirs + [env.get('PATH', os.defpath)]), LC_ALL='C',
                   TMPDIR=str(self.root / 'tmp'), CC=compiler.name, CXX=cpp.name,
                   PKG_CONFIG_PATH=str(install / 'lib/pkgconfig'),
                   PKG_CONFIG_LIBDIR=str(install / 'lib/pkgconfig'),
                   GIT_CEILING_DIRECTORIES=str(self.root), GIT_CONFIG_NOSYSTEM='1')
        sources = {}
        for key, local in (('ffmpeg', ffmpeg_archive), ('vpx', vpx_archive)):
            pin = self.recipe[key]
            archive = self.root / 'archives' / pin['archive']
            copy_source(pin, archive, local)
            source = self.root / 'source' / key
            extract_source(archive, source, pin['root'])
            sources[key] = source
        for name in ('vpx', 'ffmpeg'):
            (self.root / 'work' / name).mkdir()
        vpx_flags = self.recipe['vpx']['configure'] + [
            '--prefix=' + str(install), '--target=' + ('x86_64-linux-gcc' if arch == 'x86_64' else 'arm64-linux-gcc')]
        if assembler:
            vpx_flags.append('--as=nasm')
        self.run('vpx-configure', [str(sources['vpx'] / 'configure'), *vpx_flags], self.root / 'work/vpx', env)
        self.run('vpx-build', [str(make), '-j' + str(jobs)], self.root / 'work/vpx', env)
        self.run('vpx-install', [str(make), 'install'], self.root / 'work/vpx', env)
        ffmpeg_flags = self.recipe['ffmpeg']['configure'] + ['--prefix=' + str(install), '--cc=' + compiler.name]
        if assembler:
            ffmpeg_flags.append('--x86asmexe=nasm')
        self.run('ffmpeg-configure', [str(sources['ffmpeg'] / 'configure'), *ffmpeg_flags], self.root / 'work/ffmpeg', env)
        self.run('ffmpeg-build', [str(make), '-j' + str(jobs)], self.root / 'work/ffmpeg', env)
        self.run('ffmpeg-install', [str(make), 'install'], self.root / 'work/ffmpeg', env)
        bundle = self.root / 'bundle'
        libraries = bundle_libraries(install, bundle / 'lib', self.recipe, machine, readelf)
        bundle_headers(install, bundle / 'include', self.recipe)
        if self.recipe != load_recipe() or any(digest(path) != sha for path, sha in self.inputs.items()):
            raise ValueError('Native build inputs changed; retain this output for diagnosis')
        for directory in ('sources', 'recipes', 'licenses', 'configuration'):
            (bundle / directory).mkdir()
        for path in (Path(__file__), RECIPE_PATH, PROBE_PATH):
            copy_verified(path, bundle / 'recipes' / path.name)
        for key in ('ffmpeg', 'vpx'):
            pin = self.recipe[key]
            copy_verified(self.root / 'archives' / pin['archive'], bundle / 'sources' / pin['archive'])
            (bundle / 'licenses' / key).mkdir()
            for name in pin['notices']:
                copy_verified(sources[key] / name, bundle / 'licenses' / key / name)
        for key, names in (('ffmpeg', ('config.h', 'config_components.h', 'ffbuild/config.mak')),
                           ('vpx', ('vpx_config.h', 'vpx_version.h', 'config.mk'))):
            for name in names:
                target = bundle / 'configuration' / key / name
                target.parent.mkdir(parents=True, exist_ok=True)
                copy_verified(self.root / 'work' / key / name, target)
        probe = self.root / 'probe'
        command = [str(cpp), '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pedantic',
                   '-I', str(bundle / 'include'), str(PROBE_PATH), '-L', str(bundle / 'lib'),
                   '-Wl,-rpath,' + str(bundle / 'lib'), '-lavcodec', '-lavformat', '-lavutil',
                   '-lswresample', '-lswscale', '-lvpx', '-o', str(probe)]
        # Child-only search path. Never set the Flutter/parent loader path.
        child = dict(env, LD_LIBRARY_PATH=str(bundle / 'lib'))
        self.run('probe-build', command, self.root, child)
        result = subprocess.run([str(probe)], cwd=self.root, env=child, capture_output=True, text=True, check=True)
        native = json.loads(result.stdout)
        if native.get('version') != 1 or native.get('abiMatched') is not True or native.get('fileOnly') is not True:
            raise ValueError('Native codec probe did not attest the requested build')
        write_json(self.root / 'native-probe.json', native)
        manifest = {'version': BUNDLE_VERSION, 'architecture': arch, 'recipeSha256': digest(RECIPE_PATH),
                    'builderSha256': digest(Path(__file__)), 'probeSha256': digest(PROBE_PATH),
                    'sources': {key: {name: self.recipe[key][name] for name in ('version', 'url', 'archive', 'sha256', 'bytes')}
                                for key in ('ffmpeg', 'vpx')},
                    'libraries': libraries, 'nativeProbe': native, 'files': inventory(bundle)}
        write_json(bundle / 'manifest.json', manifest)
        write_json(self.root / 'build-complete.json', {'version': BUNDLE_VERSION, 'manifestSha256': digest(bundle / 'manifest.json')})
        return bundle


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='New directory; its parent must exist')
    parser.add_argument('--ffmpeg-archive', type=Path)
    parser.add_argument('--vpx-archive', type=Path)
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--cxx', default='c++')
    parser.add_argument('--nasm', default='nasm')
    parser.add_argument('--jobs', type=int, choices=(1, 2), default=2)
    args = parser.parse_args(argv)
    try:
        builder = Builder(args.output)
        result = builder.build(ffmpeg_archive=args.ffmpeg_archive, vpx_archive=args.vpx_archive,
                               cc=args.cc, cxx=args.cxx, nasm=args.nasm, jobs=args.jobs)
        print(json.dumps({'bundle': str(result), 'complete': True}), flush=True)
        return 0
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError, tarfile.TarError) as error:
        print(str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
