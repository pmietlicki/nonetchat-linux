#!/usr/bin/env python3
"""Transfer only a closed, source-pinned WebRTC SDK between Linux CI jobs.

The cache is an optimization, never an authority for executable bytes. Both
the SDK manifest and the deterministic archive are pinned in the repository.
Source checkouts, object files and download caches never enter this artifact.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tarfile

if __package__ in (None, ''):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tool.native import build_linux_webrtc as sdk
from tool.native import prepare_linux_recording as ownership

PINS = Path(__file__).with_name('linux_webrtc_artifact_pins.json')
ARCHIVE = 'linux-webrtc-sdk.tar.gz'
TRANSPORT = 'transport.json'


def selected_pin() -> dict:
    if sys.platform != 'linux':
        raise ValueError('WebRTC artifacts require native Linux')
    values = json.loads(PINS.read_text())
    if (not isinstance(values, dict) or set(values) != {'version', 'sdks'} or
            type(values.get('version')) is not int or values['version'] != 1 or
            not isinstance(values.get('sdks'), dict)):
        raise ValueError('Unknown WebRTC artifact pins')
    pin = values.get('sdks', {}).get(sdk.sdk_arch()[1])
    if (not isinstance(pin, dict) or set(pin) != {
            'inputs', 'archive', 'manifest', 'completion', 'files', 'uncompressedBytes'} or
            pin.get('inputs') != sdk.inputs()):
        raise ValueError('Rebuild and review the WebRTC artifact pins for these sources and CPU')
    for name in ('archive', 'manifest', 'completion'):
        item = pin.get(name)
        if (not isinstance(item, dict) or set(item) != {'sha256', 'bytes'} or
                type(item['bytes']) is not int or item['bytes'] <= 0 or
                not isinstance(item['sha256'], str) or len(item['sha256']) != 64 or
                any(c not in '0123456789abcdef' for c in item['sha256'])):
            raise ValueError('Invalid pinned WebRTC artifact entry')
    for name in ('files', 'uncompressedBytes'):
        if type(pin.get(name)) is not int or pin[name] <= 0:
            raise ValueError('Invalid pinned WebRTC artifact size')
    return pin


def key(pin: dict) -> str:
    return ownership.object_key({'version': 1, 'architecture': sdk.sdk_arch()[1], 'pin': pin})


def directory(path: Path, *, create: bool = False) -> Path:
    path = path.absolute()
    if path.resolve() != path:
        raise ValueError('WebRTC artifact path aliases are not admitted')
    if create:
        path.mkdir(mode=0o700, parents=True, exist_ok=True)
    entry = path.lstat()
    if (not stat.S_ISDIR(entry.st_mode) or entry.st_uid != os.getuid() or
            entry.st_mode & (stat.S_IWGRP | stat.S_IWOTH)):
        raise ValueError('Use an ordinary privately writable owned artifact directory')
    return path


def canonical(pin: dict) -> bytes:
    value = {'version': 1, 'architecture': sdk.sdk_arch()[1], 'key': key(pin),
             'archive': pin['archive'], 'manifest': pin['manifest'], 'inputs': pin['inputs']}
    return (json.dumps(value, sort_keys=True, indent=2) + '\n').encode()


def pinned_file(path: Path, expected: dict) -> None:
    ownership.regular(path)
    entry = path.stat()
    if entry.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
        raise ValueError('Shared writable WebRTC artifact retained')
    if entry.st_size != expected['bytes'] or sdk.files.digest(path) != expected['sha256']:
        raise ValueError('Pinned WebRTC artifact bytes changed')


def verify_archive(path: Path, pin: dict) -> None:
    directory(path)
    if set(p.name for p in path.iterdir()) != {ARCHIVE, TRANSPORT}:
        raise ValueError('Foreign WebRTC artifact entry retained')
    metadata = path / TRANSPORT
    ownership.regular(metadata)
    expected = canonical(pin)
    if metadata.stat().st_size != len(expected) or metadata.read_bytes() != expected:
        raise ValueError('WebRTC artifact provenance changed')
    pinned_file(path / ARCHIVE, pin['archive'])


def verify_bundle(path: Path, pin: dict) -> dict:
    manifest = sdk.verify_sdk(path)
    pinned_file(path / 'manifest.json', pin['manifest'])
    pinned_file(path / 'sdk-complete.json', pin['completion'])
    inventory = sdk.files.inventory(path)
    if len(inventory) != pin['files'] or sum(v['bytes'] for v in inventory.values()) != pin['uncompressedBytes']:
        raise ValueError('Pinned SDK inventory size changed')
    return manifest


def pack(source: Path, output: Path, pin: dict) -> None:
    verify_bundle(source, pin)
    expected = sdk.files.inventory(source)
    output.mkdir(mode=0o700)
    target = output / ARCHIVE
    # USTAR has no extended names/metadata. Fixed owners, order, permissions,
    # compression level and mtime reproduce the reviewed transfer experiment.
    with target.open('xb') as raw, gzip.GzipFile(
            filename='', mode='wb', fileobj=raw, mtime=0, compresslevel=9) as compressed, \
            tarfile.open(fileobj=compressed, mode='w', format=tarfile.USTAR_FORMAT) as archive:
        os.fchmod(raw.fileno(), 0o600)
        for name, value in sorted(expected.items()):
            sdk.relative(name)
            path = source / name
            ownership.regular(path)
            before = path.stat()
            member = tarfile.TarInfo(name)
            member.size, member.mtime = value['bytes'], 0
            member.mode = 0o755 if name.startswith('lib/') else 0o644
            with path.open('rb') as stream:
                archive.addfile(member, stream)
            after = path.stat()
            identity = lambda info: (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns)
            if identity(before) != identity(after) or sdk.files.digest(path) != value['sha256']:
                raise ValueError('SDK changed during artifact creation; retain attempt')
    verify_bundle(source, pin)
    if sdk.files.inventory(source) != expected:
        raise ValueError('SDK inventory changed during artifact creation')
    with (output / TRANSPORT).open('xb') as stream:
        os.fchmod(stream.fileno(), 0o600)
        stream.write(canonical(pin))
    verify_archive(output, pin)


def extract(source: Path, output: Path, pin: dict) -> None:
    # This SHA/length check precedes gzip or tar interpretation. A modified cache
    # cannot increase allocation, add a link, or forge executable provenance.
    verify_archive(source, pin)
    output.mkdir(mode=0o700)
    expected, seen = None, set()
    with tarfile.open(source / ARCHIVE, mode='r:gz') as archive:
        # The two fixed-size manifests are authenticated before any payload IO.
        metadata = {}
        for name, label in (('manifest.json', 'manifest'), ('sdk-complete.json', 'completion')):
            member = archive.getmember(name)
            if member.type != tarfile.REGTYPE or member.size != pin[label]['bytes']:
                raise ValueError('Invalid pinned SDK manifest member')
            stream = archive.extractfile(member)
            if stream is None:
                raise ValueError('Missing SDK manifest bytes')
            with stream:
                data = stream.read()
            if hashlib.sha256(data).hexdigest() != pin[label]['sha256']:
                raise ValueError('SDK manifest pin changed')
            metadata[name] = data
        manifest = json.loads(metadata['manifest.json'])
        expected = dict(manifest['files'])
        for name, label in (('manifest.json', 'manifest'), ('sdk-complete.json', 'completion')):
            expected[name] = pin[label]
        if len(expected) != pin['files'] or sum(v['bytes'] for v in expected.values()) != pin['uncompressedBytes']:
            raise ValueError('Pinned SDK extraction inventory changed')
        for member in archive:
            sdk.relative(member.name)
            if (member.name in seen or member.name not in expected or member.type != tarfile.REGTYPE or
                    member.pax_headers or member.size != expected[member.name]['bytes'] or
                    member.mode != (0o755 if member.name.startswith('lib/') else 0o644)):
                raise ValueError('Foreign SDK archive member retained')
            destination = output / member.name
            destination.parent.mkdir(mode=0o755, parents=True, exist_ok=True)
            stream = archive.extractfile(member)
            if stream is None:
                raise ValueError('Missing SDK artifact payload')
            with stream, destination.open('xb') as target:
                remaining = member.size
                while remaining:
                    data = stream.read(min(65536, remaining))
                    if not data:
                        raise ValueError('Truncated SDK artifact payload')
                    target.write(data)
                    remaining -= len(data)
                if stream.read(1):
                    raise ValueError('Oversized SDK artifact payload')
            destination.chmod(member.mode)
            pinned_file(destination, expected[member.name])
            seen.add(member.name)
        if seen != set(expected):
            raise ValueError('Incomplete SDK artifact retained')
    verify_bundle(output, pin)
    verify_archive(source, pin)


def prepare(cache: Path, work: Path, output: Path, *, supplied: Path | None = None) -> Path:
    pin = selected_pin()
    output = output.absolute()
    directory(output.parent, create=True)
    if output.exists() or output.is_symlink():
        raise FileExistsError('Artifact destination already exists; retain it')
    closed = directory(cache / 'closed', create=True)
    closed_identity = (closed.stat().st_dev, closed.stat().st_ino)

    def check_closed():
        directory(closed)
        if (closed.stat().st_dev, closed.stat().st_ino) != closed_identity:
            raise ValueError('Artifact cache was replaced; retain all attempts')

    cached = closed / key(pin)
    with ownership.BuildCache(work, create=True, purpose='nonet/linux-webrtc-build') as owner:
        attempt = owner.attempt()
        if cached.exists() or cached.is_symlink():
            verify_archive(cached, pin)  # A corrupt hit never triggers rebuilding.
        else:
            source = supplied if supplied is not None else sdk.Builder(attempt / 'source-build').build(jobs=2)
            candidate = attempt / 'artifact'
            pack(source, candidate, pin)
            owner.check()
            check_closed()
            try:
                ownership.move_new(candidate, cached)
            except FileExistsError:
                verify_archive(cached, pin)  # Preserve a concurrent winning entry and our attempt.
        copied = attempt / 'transfer'
        copied.mkdir(mode=0o700)
        for name in (ARCHIVE, TRANSPORT):
            sdk.files.copy_verified(cached / name, copied / name)
            (copied / name).chmod(0o600)
        verify_archive(cached, pin)
        verify_archive(copied, pin)
        check_closed()
        owner.publish(copied, output)
    return output


def receive(artifact: Path, output: Path, pin: dict) -> None:
    """Read untrusted CI input into a new private scope before interpreting it.

    GitLab controls received permissions/ownership, never the approved bytes.
    Cache and publication guards stay strict; no chmod/adoption of input occurs.
    """
    source = artifact.absolute()
    if source.resolve() != source:
        raise ValueError('WebRTC artifact path aliases are not admitted')
    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC
    root = os.open(source, flags | os.O_DIRECTORY)
    try:
        def identity(entry):
            return (entry.st_dev, entry.st_ino, entry.st_mode, entry.st_uid,
                    entry.st_gid, entry.st_nlink, entry.st_size,
                    entry.st_mtime_ns, entry.st_ctime_ns)

        original = identity(os.fstat(root))
        names = {ARCHIVE, TRANSPORT}

        def check_source():
            if (identity(source.lstat()) != original or
                    identity(os.fstat(root)) != original or set(os.listdir(root)) != names):
                raise ValueError('Received WebRTC artifact directory changed')

        check_source()
        output.mkdir(mode=0o700)
        metadata = canonical(pin)
        expected = {ARCHIVE: pin['archive'], TRANSPORT: {
            'bytes': len(metadata), 'sha256': hashlib.sha256(metadata).hexdigest()}}
        for name in (TRANSPORT, ARCHIVE):
            check_source()
            entry = os.stat(name, dir_fd=root, follow_symlinks=False)
            limit = expected[name]
            if (not stat.S_ISREG(entry.st_mode) or entry.st_nlink != 1 or
                    entry.st_size != limit['bytes']):
                raise ValueError('Received WebRTC artifact is not a pinned regular file')
            try:
                descriptor = os.open(name, flags | os.O_NONBLOCK, dir_fd=root)
            except OSError as error:
                raise ValueError('Received WebRTC artifact changed before opening') from error
            try:
                before = os.fstat(descriptor)
                if (not stat.S_ISREG(before.st_mode) or before.st_nlink != 1 or
                        identity(before) != identity(entry)):
                    raise ValueError('Received WebRTC artifact is not a pinned regular file')
                snapshot = identity(before)
                digest = hashlib.sha256()
                count = 0
                with (output / name).open('xb') as copied:
                    os.fchmod(copied.fileno(), 0o600)
                    while True:
                        block = os.read(descriptor, min(shutil.COPY_BUFSIZE, limit['bytes'] - count + 1))
                        if not block:
                            break
                        count += len(block)
                        if count > limit['bytes']:
                            raise ValueError('Received WebRTC artifact grew during copy')
                        copied.write(block)
                        digest.update(block)
                    copied.flush()
                    os.fsync(copied.fileno())
                if (count != limit['bytes'] or digest.hexdigest() != limit['sha256'] or
                        identity(os.fstat(descriptor)) != snapshot or
                        identity(os.stat(name, dir_fd=root, follow_symlinks=False)) != snapshot):
                    raise ValueError('Received WebRTC artifact bytes or ownership changed')
                check_source()
            finally:
                os.close(descriptor)
        verify_archive(output, pin)
    finally:
        os.close(root)


def restore(artifact: Path, work: Path, output: Path) -> Path:
    pin = selected_pin()
    source = artifact.absolute()
    if any(path == source or source in path.parents for path in (work.absolute(), output.absolute())):
        raise ValueError('Restore output/work must stay outside the received artifact')
    output = output.absolute()
    directory(output.parent, create=True)
    if output.exists() or output.is_symlink():
        raise FileExistsError('SDK destination already exists; retain it')
    with ownership.BuildCache(work, create=True, purpose='nonet/linux-webrtc-build') as owner:
        attempt = owner.attempt()
        received = attempt / 'received'
        receive(artifact, received, pin)
        owner.check()
        candidate = attempt / 'sdk'
        extract(received, candidate, pin)
        owner.publish(candidate, output)
        verify_bundle(output, pin)
    return output


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('key')
    create = commands.add_parser('prepare')
    create.add_argument('--cache', required=True, type=Path)
    create.add_argument('--work', required=True, type=Path)
    create.add_argument('--output', required=True, type=Path)
    create.add_argument('--sdk', type=Path)
    recover = commands.add_parser('restore')
    recover.add_argument('--artifact', required=True, type=Path)
    recover.add_argument('--work', required=True, type=Path)
    recover.add_argument('--output', required=True, type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == 'key':
            result = key(selected_pin())
        elif args.command == 'prepare':
            result = prepare(args.cache, args.work, args.output, supplied=args.sdk)
        else:
            result = restore(args.artifact, args.work, args.output)
        print(result, flush=True)
        return 0
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, tarfile.TarError,
            subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
