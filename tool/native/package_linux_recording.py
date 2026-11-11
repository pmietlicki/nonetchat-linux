#!/usr/bin/env python3
"""Package the private Linux codec helper from the exact header-bearing SDK.

This is a build tool, not a runtime dependency check or a product capability.
It creates a new output only, keeps LGPL libraries replaceable and never loads
them in Flutter. Application/engine integration is deliberately separate.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys

if __package__ in (None, ''):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tool.native import build_linux_recording as sdk_build

ROOT = Path(__file__).resolve().parents[2]
NATIVE = ROOT / 'linux/native'
SOURCES = tuple('linux/native/' + name + '.cc' for name in (
    'monitor_codec_main', 'monitor_codec_worker', 'monitor_recording_ipc',
    'monitor_media_writer', 'monitor_media_inspector', 'monitor_container_budget', 'monitor_recording_file',
    'monitor_video_normalizer'))
HEADERS = tuple('linux/native/' + name + '.h' for name in (
    'monitor_codec_worker', 'monitor_recording_ipc', 'monitor_media_writer',
    'monitor_container_budget', 'monitor_recording_file', 'monitor_video_normalizer',
    'monitor_media_inspector', 'monitor_audio_decoder', 'monitor_video_decoder', 'monitor_media_decoder', 'monitor_codec_runtime', 'monitor_inspection_memory')) + (
    'native/local_pcm_queue.h', 'native/local_video_queue.h')
PROGRAM = 'nonet-monitor-codec'
RPATH = '$ORIGIN/lib'


def verify_sdk(path: Path) -> tuple[dict, dict]:
    """Validate local build provenance and all inputs before invoking a compiler.

    These are integrity checks on our private build output, not a signature or
    an authentication mechanism for downloaded third-party binary packages.
    """
    root = path.absolute()
    if root.resolve(strict=True) != root or not stat.S_ISDIR(root.lstat().st_mode):
        raise ValueError('Use the original ordinary SDK directory, without path aliases')
    manifest_path = root / 'manifest.json'
    if not stat.S_ISREG(manifest_path.lstat().st_mode):
        raise ValueError('SDK manifest must be an ordinary file')
    manifest = json.loads(manifest_path.read_text(encoding='utf-8'))
    files = sdk_build.inventory(root)
    expected_files = dict(manifest['files'])
    if 'manifest.json' in expected_files:
        raise ValueError('Recursive SDK manifest')
    expected_files['manifest.json'] = {'sha256': sdk_build.digest(manifest_path),
                                     'bytes': manifest_path.stat().st_size}
    if files != expected_files:
        raise ValueError('SDK inventory changed')
    for name, value in files.items():
        if 'link' in value and not name.startswith('lib/'):
            raise ValueError('Only shared-library SDK links are permitted')
        if name != 'manifest.json' and name.split('/')[0] not in (
                'include', 'lib', 'sources', 'recipes', 'configuration', 'licenses'):
            raise ValueError('Foreign SDK inventory root')
    recipe = sdk_build.load_recipe()
    if (type(manifest.get('version')) is not int or manifest['version'] != sdk_build.BUNDLE_VERSION or
            manifest.get('architecture') != sdk_build.target_arch()[0]):
        raise ValueError('Rebuild the header-bearing SDK for this native architecture')
    for key, source in (('recipeSha256', sdk_build.RECIPE_PATH),
                        ('builderSha256', Path(sdk_build.__file__)),
                        ('probeSha256', sdk_build.PROBE_PATH)):
        if manifest.get(key) != sdk_build.digest(source):
            raise ValueError('SDK build provenance changed: ' + key)
        copied = root / 'recipes' / source.name
        if sdk_build.digest(copied) != manifest[key]:
            raise ValueError('SDK bundled recipe changed')
    probe = manifest.get('nativeProbe', {})
    if (probe.get('version') != 1 or probe.get('license') != 'LGPL version 2.1 or later' or
            probe.get('ffmpeg') != recipe['ffmpeg']['version'] or
            probe.get('vpx') != recipe['vpx']['version'] or
            any(probe.get(key) is not True for key in (
                'aacEncoder', 'vp8Encoder', 'aacDecoder', 'vp8Decoder',
                'm4a', 'matroska', 'fileOnly', 'abiMatched'))):
        raise ValueError('Incomplete SDK capability probe')
    for key in ('ffmpeg', 'vpx'):
        pin = recipe[key]
        expected = {name: pin[name] for name in ('version', 'url', 'archive', 'sha256', 'bytes')}
        archive = root / 'sources' / pin['archive']
        if (manifest.get('sources', {}).get(key) != expected or
                archive.stat().st_size != pin['bytes'] or sdk_build.digest(archive) != pin['sha256']):
            raise ValueError('Pinned SDK source archive changed')
        for name in pin['notices']:
            if not stat.S_ISREG((root / 'licenses' / key / name).lstat().st_mode):
                raise ValueError('Original SDK notice missing')
    expected_libraries = {f'lib{name}.so.{major}' for pin in (recipe['ffmpeg'], recipe['vpx'])
                          for name, major in pin['libraries'].items()}
    if set(manifest.get('libraries', {})) != expected_libraries:
        raise ValueError('Incomplete SDK shared libraries')
    if any('lib/' + name not in files for name in expected_libraries):
        raise ValueError('Installed SDK shared library missing')
    configuration = ('ffmpeg/config.h', 'ffmpeg/config_components.h', 'ffmpeg/ffbuild/config.mak',
                     'vpx/vpx_config.h', 'vpx/vpx_version.h', 'vpx/config.mk')
    if any('configuration/' + name not in files for name in configuration):
        raise ValueError('Installed SDK rebuild configuration missing')
    required = {f'include/lib{name}/{name}.h' for name in recipe['ffmpeg']['libraries']}
    required.add('include/vpx/vpx_encoder.h')
    if not required.issubset(files):
        raise ValueError('Installed SDK headers missing')
    for name, value in files.items():
        if name.startswith('include/') and ('link' in value or not name.endswith('.h')):
            raise ValueError('Foreign SDK header entry')
    return manifest, files


def copy_sdk(source: Path, target: Path, expected: dict) -> None:
    target.mkdir()
    for name, value in sorted(expected.items()):
        destination = target / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        if 'link' in value:
            destination.symlink_to(value['link'])
        else:
            sdk_build.copy_verified(source / name, destination)
            destination.chmod(0o755 if name.startswith('lib/') else 0o644)
    if sdk_build.inventory(target) != expected or sdk_build.inventory(source) != expected:
        raise ValueError('SDK changed during packaging; retain incomplete output')


def verify_program(path: Path, machine: int, readelf: Path, libraries: dict) -> None:
    with path.open('rb') as stream:
        header = stream.read(64)
    if (len(header) != 64 or header[:7] != b'\x7fELF\x02\x01\x01' or
            int.from_bytes(header[16:18], 'little') not in (2, 3) or
            int.from_bytes(header[18:20], 'little') != machine):
        raise ValueError('Unexpected helper executable ELF')
    dynamic = subprocess.run([str(readelf), '-d', str(path)], check=True,
                             capture_output=True, text=True).stdout
    if (re.findall(r'\(RPATH\).*\[([^\]]+)\]', dynamic) != [RPATH] or
            '(RUNPATH)' in dynamic):
        raise ValueError('Helper must use only its relative transitive codec RPATH')
    needed = re.findall(r'\(NEEDED\).*\[([^\]]+)\]', dynamic)
    if not any(name.startswith('libavcodec.') for name in needed):
        raise ValueError('Helper did not link the recording codec')
    for name in needed:
        if '/' in name or (name.startswith(('libav', 'libsw', 'libvpx')) and name not in libraries):
            raise ValueError('Foreign helper library dependency')


def build_package(sdk: Path, output: Path, *, cxx: str = 'c++') -> Path:
    if sys.platform != 'linux':
        raise ValueError('Use a native Linux build')
    manifest, sdk_files = verify_sdk(sdk)
    sdk = sdk.absolute()
    root = output.parent.resolve(strict=True) / output.name
    compiler, readelf = (sdk_build.executable(name) for name in (cxx, 'readelf'))
    arch, machine = sdk_build.target_arch()
    inputs = {name: sdk_build.digest(ROOT / name) for name in SOURCES + HEADERS}
    packager_sha = sdk_build.digest(Path(__file__))
    # No cleanup/adoption path. Failed builds remain owned and inspectable.
    root.mkdir(mode=0o700)
    runtime = root / 'runtime'
    copy_sdk(sdk, runtime, sdk_files)
    (runtime / 'manifest.json').rename(runtime / 'sdk-manifest.json')
    libraries = runtime / 'lib'
    for name, expected in manifest['libraries'].items():
        if sdk_build.library_info(libraries / name, machine, readelf) != expected:
            raise ValueError('SDK ELF provenance changed')
    program = runtime / PROGRAM
    command = [str(compiler), '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', '-pedantic',
               '-pthread', '-I', str(ROOT), '-I', str(NATIVE),
               '-I', str(runtime / 'include'), *[str(ROOT / name) for name in SOURCES],
               '-L', str(libraries), '-lavformat', '-lavcodec', '-lswscale', '-lswresample',
               '-lavutil', '-lvpx', '-Wl,--disable-new-dtags,-rpath,' + RPATH, '-o', str(program)]
    env = {key: value for key, value in os.environ.items()
           if key in ('PATH', 'HOME', 'USER', 'LOGNAME', 'LANG')}
    env.update(LC_ALL='C')
    with (root / 'compile.log').open('x') as log:
        result = subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT)
    sdk_build.write_json(root / 'compile.json', {'command': command, 'exit': result.returncode})
    if result.returncode:
        raise RuntimeError('Codec helper compilation failed; see ' + str(root / 'compile.log'))
    program.chmod(0o755)
    verify_program(program, machine, readelf, manifest['libraries'])
    if (verify_sdk(sdk) != (manifest, sdk_files) or
            any(sdk_build.digest(ROOT / name) != sha for name, sha in inputs.items()) or
            sdk_build.digest(Path(__file__)) != packager_sha):
        raise ValueError('Helper build inputs changed; retain incomplete output')
    executable = {'name': PROGRAM, 'sha256': sdk_build.digest(program), 'bytes': program.stat().st_size}
    include = root / 'include'
    include.mkdir()
    with (include / 'nonet_monitor_codec_program.h').open('x') as header:
        header.write('#ifndef NONET_MONITOR_CODEC_PROGRAM_H_\n#define NONET_MONITOR_CODEC_PROGRAM_H_\n'
                     '#include <cstdint>\nnamespace nonet {\n'
                     f'inline constexpr char kMonitorCodecExecutableName[] = "{PROGRAM}";\n'
                     f'inline constexpr char kMonitorCodecExecutableSha256[] = "{executable["sha256"]}";\n'
                     f'inline constexpr std::uint64_t kMonitorCodecExecutableBytes = {executable["bytes"]}ULL;\n'
                     '}  // namespace nonet\n#endif\n')
    sdk_build.write_json(runtime / 'manifest.json', {
        'version': 1, 'architecture': arch, 'sdkManifestSha256': sdk_build.digest(sdk / 'manifest.json'),
        'packagerSha256': packager_sha, 'nativeInputs': inputs, 'program': executable,
        'files': sdk_build.inventory(runtime)})
    sdk_build.write_json(root / 'package-complete.json', {
        'version': 1, 'manifestSha256': sdk_build.digest(runtime / 'manifest.json'),
        'parentHeaderSha256': sdk_build.digest(include / 'nonet_monitor_codec_program.h')})
    return runtime


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk', required=True, type=Path, help='Exact SDK v2 bundle directory')
    parser.add_argument('--output', required=True, type=Path, help='New output, existing parent')
    parser.add_argument('--cxx', default='c++')
    args = parser.parse_args(argv)
    try:
        runtime = build_package(args.sdk, args.output, cxx=args.cxx)
        print(json.dumps({'runtime': str(runtime), 'complete': True}), flush=True)
        return 0
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
