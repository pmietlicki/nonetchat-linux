#!/usr/bin/env python3
"""Rebuild the pinned Linux WebRTC SDK with recoverable audio initialization.

The source checkout, toolchains and outputs are private to a fresh build. No
pub cache, system library, personal audio service or remote build is used.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import subprocess
import sys
import tempfile

if __package__ in (None, ''):
    import build_linux_recording as files
else:
    from . import build_linux_recording as files

HERE = Path(__file__).resolve().parent
RECIPE = HERE / 'linux_webrtc_recipe.json'
PATCH = HERE / 'linux_webrtc_adm.patch'
PROBE = HERE / 'linux_webrtc_probe.cc'
NOTICES = HERE / 'linux_webrtc_notices.json'
VERSION = 1


def inputs() -> dict:
    return {path.name: files.digest(path) for path in (
        Path(__file__), Path(files.__file__), RECIPE, PATCH, PROBE, NOTICES)}


def relative(name: str) -> None:
    path = PurePosixPath(name)
    if (not isinstance(name, str) or path.is_absolute() or '..' in path.parts or
            '\\' in name or path.as_posix() != name or not path.parts):
        raise ValueError('Invalid pinned WebRTC relative path')


def load_recipe() -> dict:
    value = json.loads(RECIPE.read_text())
    if (set(value) != {'version', 'sdk', 'core', 'depot_tools', 'custom_vars', 'gn_args'} or
            type(value['version']) is not int or value['version'] != 1):
        raise ValueError('Review the Linux WebRTC recipe version')
    for name in ('sdk', 'core', 'depot_tools'):
        item = value[name]
        if (not re.fullmatch('[a-f0-9]{40}', item['revision']) or
                not item['url'].startswith('https://') or
                not item['url'].endswith('.git')):
            raise ValueError('Expected an explicit public WebRTC source revision')
    for collection in ('files', 'patches'):
        for name, digest in value['sdk'][collection].items():
            relative(name)
            if not re.fullmatch('[a-f0-9]{64}', digest):
                raise ValueError('Invalid WebRTC source digest')
    for collection in ('custom_vars', 'gn_args'):
        for key, setting in value[collection].items():
            if (not re.fullmatch('[a-z][a-z_0-9]*', key) or
                    type(setting) not in (bool, int, str) or
                    isinstance(setting, str) and ('\n' in setting or '\r' in setting)):
                raise ValueError('Invalid WebRTC build argument')
    args = value['gn_args']
    if (args.get('target_os') != 'linux' or args.get('is_debug') is not False or
            args.get('use_remoteexec') is not False or args.get('use_siso') is not False or
            'target_cpu' in args):
        raise ValueError('Use the native, local Linux release recipe')
    return value


def sdk_arch() -> tuple[str, str, int]:
    arch, machine = files.target_arch()
    return ('x64' if arch == 'x86_64' else 'arm64'), arch, machine


def gn_arguments(recipe: dict, cpu: str) -> str:
    if cpu not in ('x64', 'arm64'):
        raise ValueError('Unsupported WebRTC target CPU')
    return ''.join(name + '=' + json.dumps(value, ensure_ascii=True) + '\n'
                   for name, value in dict(recipe['gn_args'], target_cpu=cpu).items())


def copy_notices(sdk: Path, core: Path, destination: Path) -> None:
    """Copy the manually reviewed original texts, without a licence policy gate."""
    value = json.loads(NOTICES.read_text())
    if type(value.get('version')) is not int or value['version'] != 1:
        raise ValueError('Review the original WebRTC notice inventory')
    origin = value['inventorySource']
    relative(origin['path'])
    if (origin['revision'] != load_recipe()['core']['revision'] or
            files.digest(core / origin['path']) != origin['sha256']):
        raise ValueError('WebRTC notice source provenance changed')
    planned = {}
    for item in value['notices']:
        component = item['component']
        if not re.fullmatch('[A-Za-z0-9_+.-]+', component) or component in ('.', '..'):
            raise ValueError('Invalid WebRTC notice component')
        if item['root'] not in ('sdk', 'core'):
            raise ValueError('Unknown WebRTC notice source root')
        root = sdk if item['root'] == 'sdk' else core
        for name, expected in item['files'].items():
            relative(name)
            source = root / name
            target = component + '/' + Path(name).name
            if (target in planned or not stat.S_ISREG(source.lstat().st_mode) or
                    source.stat().st_size != expected['bytes'] or
                    files.digest(source) != expected['sha256']):
                raise ValueError('Original WebRTC notice changed; review its provenance')
            planned[target] = source
    # Validate every input before publishing any of its notices.
    destination.mkdir()
    for name, source in planned.items():
        target = destination / name
        target.parent.mkdir(exist_ok=True)
        files.copy_verified(source, target)


def environment(root: Path, depot: Path) -> dict:
    allowed = {'PATH', 'HOME', 'USER', 'LOGNAME', 'LANG', 'LC_ALL',
               'HTTP_PROXY', 'HTTPS_PROXY', 'ALL_PROXY', 'NO_PROXY',
               'http_proxy', 'https_proxy', 'all_proxy', 'no_proxy',
               'SSL_CERT_FILE', 'SSL_CERT_DIR'}
    env = {name: value for name, value in os.environ.items() if name in allowed}
    env.update(PATH=str(depot) + os.pathsep + env.get('PATH', os.defpath),
               GIT_TERMINAL_PROMPT='0', GIT_CONFIG_GLOBAL='/dev/null',
               GIT_CONFIG_NOSYSTEM='1', GIT_ASKPASS='/bin/false',
               DEPOT_TOOLS_UPDATE='0', DEPOT_TOOLS_METRICS='0',
               DEPOT_TOOLS_COLLECT_METRICS='0', PYTHONDONTWRITEBYTECODE='1',
               CIPD_CACHE_DIR=str(root / 'cipd-cache'),
               VPYTHON_VIRTUALENV_ROOT=str(root / 'vpython-cache'),
               TMPDIR=str(root / 'tmp'))
    for name in ('XDG_CONFIG_HOME', 'XDG_CACHE_HOME', 'XDG_DATA_HOME', 'XDG_STATE_HOME'):
        path = root / name.lower()
        path.mkdir(mode=0o700)
        env[name] = str(path)
    return env


def verify_sdk(root: Path) -> dict:
    if sys.platform != 'linux':
        raise ValueError('WebRTC SDK verification requires native Linux')
    info = root.lstat()
    if (root.absolute() != root.resolve(strict=True) or not stat.S_ISDIR(info.st_mode) or
            info.st_uid != os.getuid() or info.st_mode & (stat.S_IWGRP | stat.S_IWOTH)):
        raise ValueError('Use an ordinary owned WebRTC SDK directory')
    for name in ('manifest.json', 'sdk-complete.json'):
        info = (root / name).lstat()
        if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_uid != os.getuid() or
                info.st_mode & (stat.S_IWGRP | stat.S_IWOTH)):
            raise ValueError('WebRTC SDK completion must be an ordinary owned file')
    manifest = json.loads((root / 'manifest.json').read_text())
    complete = json.loads((root / 'sdk-complete.json').read_text())
    recipe = load_recipe()
    if (type(manifest.get('version')) is not int or manifest.get('version') != VERSION or
            manifest.get('architecture') != sdk_arch()[1] or
            manifest.get('inputs') != inputs() or
            manifest.get('sourcePins') != {name: recipe[name]['revision'] for name in ('sdk', 'core', 'depot_tools')} or
            manifest.get('gnArgs') != dict(recipe['gn_args'], target_cpu=sdk_arch()[0]) or
            type(complete.get('version')) is not int or
            complete != {'version': VERSION, 'manifestSha256': files.digest(root / 'manifest.json')}):
        raise ValueError('WebRTC SDK build provenance changed')
    expected = dict(manifest['files'])
    for name in ('manifest.json', 'sdk-complete.json'):
        expected[name] = {'sha256': files.digest(root / name), 'bytes': (root / name).stat().st_size}
    if files.inventory(root) != expected:
        raise ValueError('WebRTC SDK inventory changed')
    for name in expected:
        path = root / name
        info = path.lstat()
        if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_uid != os.getuid():
            raise ValueError('WebRTC SDK contains a foreign file')
    proof = manifest.get('probe')
    if (not isinstance(proof, dict) or type(proof.get('version')) is not int or
            proof.get('version') != 1 or set(proof) != {
                'version', 'unavailableRefused', 'threadsClosed', 'descriptorsClosed'} or
            any(proof.get(name) is not True for name in (
                'unavailableRefused', 'threadsClosed', 'descriptorsClosed'))):
        raise ValueError('WebRTC SDK availability proof missing')
    return manifest


class Builder:
    def __init__(self, output: Path):
        if sys.platform != 'linux':
            raise ValueError('WebRTC rebuilding requires native Linux')
        if re.search(r'\s|[;`$<>|&]', str(output.absolute())):
            raise ValueError('Use a native build path without whitespace or shell metacharacters')
        self.root = output.parent.resolve(strict=True) / output.name
        self.root.mkdir(mode=0o700)
        self.recipe, self.inputs = load_recipe(), inputs()
        self.steps = []
        for name in ('work', 'tmp', 'logs', 'bundle'):
            (self.root / name).mkdir(mode=0o700)
        self.work = self.root / 'work'
        self.sdk, self.core, self.depot = (self.work / name for name in ('sdk', 'src', 'depot_tools'))
        self.env = environment(self.root, self.depot)
        files.write_json(self.root / 'owner.json', {'version': 1, 'purpose': 'nonet/linux-webrtc-attempt',
                                                   'root': str(self.root), 'inputs': self.inputs})
        self.git = files.executable('git')

    def run(self, label: str, command: list[str], cwd: Path, *, env: dict | None = None) -> Path:
        print(json.dumps({'step': label}), flush=True)
        log = self.root / 'logs' / (label + '.log')
        with log.open('x') as stream:
            result = subprocess.run(command, cwd=cwd, env=env or self.env,
                                    stdout=stream, stderr=subprocess.STDOUT)
        step = {'step': label, 'command': command, 'exit': result.returncode}
        self.steps.append(step)
        files.write_json(self.root / 'logs' / (label + '.json'), step)
        if result.returncode:
            raise RuntimeError('WebRTC build failed; retain the attempt and inspect ' + str(log))
        return log

    def fetch(self, label: str, path: Path, pin: dict):
        path.mkdir(mode=0o700)
        self.run(label + '-init', [str(self.git), 'init', '--quiet'], path)
        self.run(label + '-origin', [str(self.git), 'remote', 'add', 'origin', pin['url']], path)
        self.run(label + '-fetch', [str(self.git), 'fetch', '--no-tags', '--depth=1', 'origin', pin['revision']], path)
        self.run(label + '-checkout', [str(self.git), 'checkout', '--quiet', '--detach', 'FETCH_HEAD'], path)
        self.verify_checkout(path, pin['revision'])

    def verify_checkout(self, path: Path, revision: str):
        actual = subprocess.check_output([str(self.git), 'rev-parse', 'HEAD'], cwd=path, env=self.env, text=True).strip()
        status = subprocess.check_output([str(self.git), 'status', '--porcelain=v1'], cwd=path, env=self.env, text=True)
        if actual != revision or status:
            raise ValueError('Pinned WebRTC checkout changed; retain this attempt')

    def apply(self, label: str, patch: Path, path: Path):
        arguments = ['--ignore-space-change', '--ignore-whitespace', '--whitespace=nowarn', str(patch)]
        self.run(label + '-check', [str(self.git), 'apply', '--check', *arguments], path)
        self.run(label, [str(self.git), 'apply', *arguments], path)

    def copy_wrapper(self) -> dict:
        target = self.core / 'libwebrtc'
        target.mkdir()
        inventory = {}
        for name in ('include', 'src', 'patches', 'BUILD.gn', 'LICENSE', 'test'):
            source = self.sdk / name
            for path in source.rglob('*') if source.is_dir() else (source,):
                if path.is_symlink() or not (path.is_dir() or path.is_file()):
                    raise ValueError('Unexpected SDK source entry')
                if path.is_file():
                    inventory[str(path.relative_to(self.sdk))] = files.digest(path)
            if source.is_dir():
                shutil.copytree(source, target / name)
            else:
                files.copy_verified(source, target / name)
        for name, digest in inventory.items():
            if files.digest(target / name) != digest or files.digest(self.sdk / name) != digest:
                raise ValueError('SDK source changed during copy')
        return inventory

    def probe(self, bundle: Path) -> dict:
        binary = self.root / 'availability-probe'
        compiler = files.executable('g++')
        self.run('probe-build', [str(compiler), '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pedantic',
                 '-I', str(bundle / 'include'), str(PROBE), '-L', str(bundle / 'lib'),
                 '-Wl,-rpath,' + str(bundle / 'lib'), '-lwebrtc', '-pthread', '-o', str(binary)], self.root)
        with tempfile.TemporaryDirectory(prefix='nonet-webrtc-probe-', dir='/tmp') as folder:
            private = Path(folder)
            client = private / 'client.conf'
            client.write_text('autospawn = no\n')
            env = {name: value for name, value in os.environ.items() if name in ('PATH', 'LANG')}
            for name in ('XDG_CONFIG_HOME', 'XDG_CACHE_HOME', 'XDG_DATA_HOME', 'XDG_RUNTIME_DIR'):
                path = private / name.lower()
                path.mkdir(mode=0o700)
                env[name] = str(path)
            env.update(PULSE_SERVER='unix:' + str(private / 'absent'), PULSE_CLIENTCONFIG=str(client),
                       PULSE_COOKIE=str(private / 'absent-cookie'))

            def no_core():
                import resource
                resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

            # Existing actual-SDK fixture watchdog; no runtime/protocol deadline.
            result = subprocess.run([str(binary)], env=env, capture_output=True, text=True,
                                    timeout=150, preexec_fn=no_core)
        with (self.root / 'logs/probe.stdout').open('x') as stream:
            stream.write(result.stdout)
        with (self.root / 'logs/probe.stderr').open('x') as stream:
            stream.write(result.stderr)
        if result.returncode:
            raise ValueError('Actual WebRTC audio-unavailability probe failed; retain its logs')
        value = json.loads(result.stdout)
        if value != {'version': 1, 'unavailableRefused': True, 'threadsClosed': True, 'descriptorsClosed': True}:
            raise ValueError('Actual WebRTC probe did not confirm native resource closure')
        return value

    def build(self, *, jobs: int = 2) -> Path:
        if type(jobs) is not int or jobs not in (1, 2):
            raise ValueError('Use one or two native build jobs')
        cpu, arch, machine = sdk_arch()
        self.fetch('depot', self.depot, self.recipe['depot_tools'])
        self.fetch('sdk', self.sdk, self.recipe['sdk'])
        self.fetch('core', self.core, self.recipe['core'])
        for name, digest in self.recipe['sdk']['files'].items():
            if files.digest(self.sdk / name) != digest:
                raise ValueError('Pinned SDK source input changed')
        self.apply('adm-result', PATCH, self.sdk)
        config = {'name': 'src', 'url': self.recipe['core']['url'] + '@' + self.recipe['core']['revision'],
                  'managed': False, 'custom_deps': {}, 'custom_vars': self.recipe['custom_vars']}
        with (self.work / '.gclient').open('x') as stream:
            stream.write('solutions = [' + repr(config) + ']\ntarget_os = [\'linux\']\n')
        self.run('dependencies', [str(self.depot / 'gclient'), 'sync', '--nohooks', '--no-history',
                                  '--shallow', '--jobs=' + str(jobs)], self.work)
        self.verify_checkout(self.core, self.recipe['core']['revision'])
        wrapper = self.copy_wrapper()
        for index, (name, digest) in enumerate(self.recipe['sdk']['patches'].items()):
            patch = self.core / 'libwebrtc/patches' / name
            if files.digest(patch) != digest:
                raise ValueError('Vendor WebRTC patch changed')
            self.apply('vendor-' + str(index), patch, self.core)
        self.run('sysroot', ['python3', str(self.core / 'build/linux/sysroot_scripts/install-sysroot.py'),
                             '--arch=' + ('amd64' if cpu == 'x64' else 'arm64')], self.work)
        self.run('lastchange', ['python3', str(self.core / 'build/util/lastchange.py'),
                                '-o', str(self.core / 'build/util/LASTCHANGE')], self.work)
        self.run('location-tags', [str(self.depot / 'vpython3'), str(self.core / 'testing/generate_location_tags.py'),
                                  '--out', str(self.core / 'testing/location_tags.json')], self.work)
        revision_log = self.run('resolved-dependencies', [str(self.depot / 'gclient'), 'revinfo', '--actual'], self.work)
        build = self.core / 'out-nonet-release'
        arguments = gn_arguments(self.recipe, cpu)
        gn, ninja = self.core / 'buildtools/linux64/gn', self.core / 'third_party/ninja/ninja'
        self.run('gn', [str(gn), 'gen', str(build), '--root=' + str(self.core), '--args=' + arguments], self.core)
        self.run('ninja', [str(ninja), '-C', str(build), '-j' + str(jobs), 'libwebrtc'], self.core)
        if inputs() != self.inputs or load_recipe() != self.recipe:
            raise ValueError('WebRTC build inputs changed; retain all outputs')
        for name, digest in wrapper.items():
            if files.digest(self.core / 'libwebrtc' / name) != digest:
                raise ValueError('WebRTC source changed during compilation')
        bundle = self.root / 'bundle'
        shutil.copytree(self.core / 'libwebrtc/include', bundle / 'include')
        (bundle / 'lib').mkdir()
        library = bundle / 'lib/libwebrtc.so'
        files.copy_verified(build / 'libwebrtc.so', library)
        library.chmod(0o755)
        elf = files.library_info(library, machine, files.executable('readelf'))
        if elf['soname'] != 'libwebrtc.so':
            raise ValueError('Unexpected WebRTC SDK ELF name')
        for name in ('recipes', 'configuration'):
            (bundle / name).mkdir()
        for path in (Path(__file__), Path(files.__file__), RECIPE, PATCH, PROBE, NOTICES):
            files.copy_verified(path, bundle / 'recipes' / path.name)
        copy_notices(self.sdk, self.core, bundle / 'licenses')
        with (bundle / 'configuration/args.gn').open('x') as stream:
            stream.write(arguments)
        files.copy_verified(self.core / 'DEPS', bundle / 'configuration/DEPS')
        files.copy_verified(revision_log, bundle / 'configuration/dependencies.actual')
        probe = self.probe(bundle)
        manifest = {'version': VERSION, 'architecture': arch, 'inputs': self.inputs,
                    'sourcePins': {name: self.recipe[name]['revision'] for name in ('sdk', 'core', 'depot_tools')},
                    'gnArgs': dict(self.recipe['gn_args'], target_cpu=cpu), 'elf': elf,
                    'probe': probe, 'files': files.inventory(bundle)}
        files.write_json(bundle / 'manifest.json', manifest)
        files.write_json(bundle / 'sdk-complete.json', {'version': VERSION,
                         'manifestSha256': files.digest(bundle / 'manifest.json')})
        verify_sdk(bundle)
        return bundle


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--jobs', default=2, type=int, choices=(1, 2))
    args = parser.parse_args(argv)
    try:
        print(Builder(args.output).build(jobs=args.jobs), flush=True)
        return 0
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
