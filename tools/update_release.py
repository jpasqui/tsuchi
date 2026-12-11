"""What a release gives a copy of Tsuchi that updates itself: one download and a signed file that names it.

    python tools/update_release.py new-key <private key file>     make a signing key; prints the public half
    python tools/update_release.py make --key <private key file> --version 0.5.0 [--module build/module] [--out build/update]
    python tools/update_release.py verify <folder>                 check a signed file and its download with the repository's key

A tagged release makes both from its own archive: tools/ci_package.py puts the download beside the archive, and
the release workflow signs it.

A copy of Tsuchi reads the list of releases named in tools/update_channel.json, takes the newest one with a
file named as `asset` there, and believes that file only when it is signed with the key whose public half is
`public_key` there. The private half is never in the repository: a release signs with it from a secret.

The signed file is a line of 128 hexadecimal digits, the ECDSA P-256 signature (r, then s) of the SHA-256 of
everything after that line, then JSON. The download is the module followed by the process metadata of each
program, as the JSON says. framework/core/update_manifest.cpp reads both.
"""
import argparse
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))

CHANNEL = 'tools/update_channel.json'
FORMAT = 1
VERSION = r'(0|[1-9][0-9]*)(\.(0|[1-9][0-9]*)){2}(-[0-9A-Za-z-]+(\.[0-9A-Za-z-]+)*)?'
KEY = r'[0-9a-f]{128}'

# P-256, for checking a signature without a library. Signing is OpenSSL's: nothing here handles a private key.
P = 0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff
N = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551
B = 0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b
G = (0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296,
     0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5)


def _add(a, b):
    if a is None or b is None:
        return a or b
    if a[0] == b[0] and (a[1] + b[1]) % P == 0:
        return None
    slope = (3 * a[0] * a[0] - 3) * pow(2 * a[1], -1, P) if a == b else (b[1] - a[1]) * pow(b[0] - a[0], -1, P)
    x = (slope * slope - a[0] - b[0]) % P
    return x, (slope * (a[0] - x) - a[1]) % P


def _times(count, point):
    out = None
    while count:
        if count & 1:
            out = _add(out, point)
        point = _add(point, point)
        count >>= 1
    return out


def signature_valid(public, digest, signature):
    """Whether `signature` (r then s, 64 bytes) is the key's (x then y, 64 bytes) over a SHA-256 `digest`."""
    if len(public) != 64 or len(digest) != 32 or len(signature) != 64:
        return False
    x, y = int.from_bytes(public[:32], 'big'), int.from_bytes(public[32:], 'big')
    r, s = int.from_bytes(signature[:32], 'big'), int.from_bytes(signature[32:], 'big')
    if not (0 < r < N and 0 < s < N and x < P and y < P and (y * y - x * x * x + 3 * x - B) % P == 0):
        return False
    inverse = pow(s, -1, N)
    point = _add(_times(int.from_bytes(digest, 'big') * inverse % N, G), _times(r * inverse % N, (x, y)))
    return point is not None and point[0] % N == r


def channel(root=ROOT):
    """Where a release build looks, and the key it believes: {'feed', 'asset', 'public_key' (hex or None)}."""
    data = json.loads((Path(root) / CHANNEL).read_text(encoding='utf-8'))
    feed, asset, key = data.get('feed'), data.get('asset'), data.get('public_key')
    if not isinstance(feed, str) or not re.fullmatch(r'https://[!-~]{1,2000}', feed) or '"' in feed or '\\' in feed:
        raise ValueError(CHANNEL + ': feed must be an https address')
    if not isinstance(asset, str) or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,94}', asset):
        raise ValueError(CHANNEL + ': asset must be a file name')
    if key is not None and (not isinstance(key, str) or not re.fullmatch(KEY, key)):
        raise ValueError(CHANNEL + ': public_key must be 128 lowercase hexadecimal digits, or null')
    return {'feed': feed, 'asset': asset, 'public_key': key}


def identity(root=ROOT, module='subsdk9', version=None, release=False, feed=None, key=None):
    """What a build of the module knows of itself for updating: its release, and where it looks for a newer one.

    Only a release looks anywhere: `release` gives it the repository's channel, when that has a key. `feed` and
    `key` are a test's own, and mark the build as a test's, which is never packaged.
    """
    import schema_identity
    version = version or schema_identity.release_version(root) or '0.0.0'
    if not re.fullmatch(VERSION, version):
        raise ValueError('The release a module is built as must look like 0.5.0 or 0.5.0-rc.1')
    out = {'version': version, 'module': module, 'feed': '', 'asset': '', 'public_key': None, 'test': feed is not None or key is not None}
    if out['test']:
        if not feed or not key or not re.fullmatch(KEY, key) or not re.fullmatch(r'https://[!-~]{1,2000}', feed) or '"' in feed or '\\' in feed:
            raise ValueError("A test's update channel needs both an https address and a public key")
        out.update(feed=feed, asset=channel(root)['asset'], public_key=key)
    elif release:
        known = channel(root)
        if known['public_key']:
            out.update(known)
    return out


def identity_header(known):
    key = bytes.fromhex(known['public_key']) if known['public_key'] else bytes(64)
    return ('// Generated by tools/update_release.py for this build of the module. Do not edit.\n'
            '#pragma once\n'
            'namespace tsuchi::update_identity {\n'
            f'inline constexpr char version[] = "{known["version"]}";\n'
            f'inline constexpr char module[] = "{known["module"]}";\n'
            f'inline constexpr char feed[] = "{known["feed"]}";\n'
            f'inline constexpr char asset[] = "{known["asset"]}";\n'
            f'inline constexpr bool has_key = {"true" if known["public_key"] else "false"};\n'
            'inline constexpr unsigned char key[64] = {' + ','.join(str(b) for b in key) + '};\n'
            '}\n')


def _openssl(*parts, data=None):
    from host_tools import find_openssl
    openssl = find_openssl()
    if openssl is None:
        raise ValueError('OpenSSL is needed to make or use a signing key')
    return subprocess.run([str(openssl), *map(str, parts)], input=data, check=True, capture_output=True).stdout


def public_key(private):
    """The public half (x then y, hex) of a private key file."""
    der = _openssl('ec', '-in', private, '-pubout', '-outform', 'DER')
    if len(der) < 65 or der[-65] != 4:
        raise ValueError('The key is not a P-256 key')
    return der[-64:].hex()


def new_key(private):
    private = Path(private)
    if private.exists():
        raise ValueError(f'{private} is already there: a key is never written over')
    if ROOT in private.resolve().parents and 'private' not in private.resolve().relative_to(ROOT).parts[:1]:
        raise ValueError('A signing key does not belong in the repository')
    _openssl('ecparam', '-name', 'prime256v1', '-genkey', '-noout', '-out', private)
    return public_key(private)


def sign(body, private):
    """The first line of a signed file: the signature of `body`, r then s, as hex."""
    with tempfile.TemporaryDirectory(prefix='tsuchi-update-sign-') as work:
        text = Path(work) / 'body'
        text.write_bytes(body)
        der = _openssl('dgst', '-sha256', '-sign', private, text)
    # SEQUENCE { INTEGER r, INTEGER s }, each at most 33 bytes.
    if len(der) < 8 or der[0] != 0x30 or der[1] != len(der) - 2 or der[2] != 2:
        raise ValueError('OpenSSL gave a signature that is not a P-256 one')
    r_end = 4 + der[3]
    if r_end + 2 > len(der) or der[r_end] != 2 or r_end + 2 + der[r_end + 1] != len(der):
        raise ValueError('OpenSSL gave a signature that is not a P-256 one')
    r, s = int.from_bytes(der[4:r_end], 'big'), int.from_bytes(der[r_end + 2:], 'big')
    return (r.to_bytes(32, 'big') + s.to_bytes(32, 'big')).hex()


def payload_name(version):
    return f'Tsuchi-update-{version}.bin'


def contents(module, metadata, builds, version, module_name='subsdk9'):
    """(the download's bytes, the JSON that names its parts) for a module, {program ID: process metadata} and the
    keys of the builds of the game the module serves."""
    if not re.fullmatch(VERSION, version):
        raise ValueError('A release looks like 0.5.0 or 0.5.0-rc.1')
    if not module or not metadata or not builds:
        raise ValueError('A release needs a module, process metadata and the builds it serves')
    data, parts = bytearray(), {}

    def part(raw):
        out = {'offset': len(data), 'bytes': len(raw), 'sha256': hashlib.sha256(raw).hexdigest()}
        data.extend(raw)
        return out
    module_part = {'name': module_name, **part(module)}
    for program in sorted(metadata):
        parts[f'{program:016X}'] = part(metadata[program])
    body = {'format': FORMAT, 'version': version,
            'payload': {'name': payload_name(version), 'bytes': len(data), 'sha256': hashlib.sha256(bytes(data)).hexdigest()},
            'module': module_part, 'builds': list(builds), 'metadata': parts}
    return bytes(data), (json.dumps(body, indent=1) + '\n').encode('utf-8')


def from_archive(archive):
    """(the release, the download's bytes, the JSON that names its parts) for a release archive that
    tools/package_release.py made: the module and the process metadata are the ones in its emulators' folders."""
    import zipfile
    try:
        with zipfile.ZipFile(archive) as packed:
            listed = json.loads(packed.read('release.json'))
            version, module_file, builds = listed['module_version'], listed['module_file'], listed['builds']
            metadata, modules = {}, set()
            for each in builds:
                folder = each['emulator_folder'] + '/'
                metadata[int(each['program_id'], 16)] = packed.read(folder + 'exefs/main.npdm')
                modules.add(packed.read(folder + module_file))
            keys = [each['key'] for each in builds]
    except (KeyError, TypeError, ValueError, OSError, zipfile.BadZipFile) as error:
        raise ValueError('The archive is not a release of Tsuchi that names its module') from error
    if len(modules) != 1:
        raise ValueError("The archive's emulator folders do not hold one module")
    data, body = contents(modules.pop(), metadata, keys, version, Path(module_file).name)
    return version, data, body


def signed(body, private):
    return sign(body, private).encode('ascii') + b'\n' + body


def check(text, payload, key):
    """Raises ValueError unless `text` is signed by `key` (hex) and names exactly `payload`. Gives the JSON."""
    line, _, body = text.partition(b'\n')
    if not re.fullmatch(rb'[0-9a-f]{128}', line) or not signature_valid(bytes.fromhex(key), hashlib.sha256(body).digest(), bytes.fromhex(line.decode())):
        raise ValueError('The file is not signed with the key')
    named = json.loads(body)
    if named.get('format') != FORMAT or named['payload']['bytes'] != len(payload) or named['payload']['sha256'] != hashlib.sha256(payload).hexdigest():
        raise ValueError('The signed file names another download')
    for part in (named['module'], *named['metadata'].values()):
        raw = payload[part['offset']:part['offset'] + part['bytes']]
        if len(raw) != part['bytes'] or hashlib.sha256(raw).hexdigest() != part['sha256']:
            raise ValueError('The download does not hold what the signed file names')
    return named


def make(module_folder, out, private, version, root=ROOT):
    """Writes the signed file and the download for the module build in `module_folder`. Returns their names."""
    from gen import game_table
    import process_metadata
    module_folder, out = Path(module_folder), Path(out)
    report = json.loads((module_folder / 'report.json').read_text(encoding='utf-8'))
    known = channel(root)
    update = report.get('update') or {}
    if report.get('selfcheck') or report.get('code_access') is not True or update.get('test'):
        raise ValueError('Only the production module with code access is given out as an update')
    if update.get('version') != version:
        raise ValueError(f"The module was built as {update.get('version')}, not {version}")
    if public_key(private) != known['public_key']:
        raise ValueError('The signing key is not the one ' + CHANNEL + ' names')
    builds = game_table.load_builds(Path(root) / 'game/table.yaml')
    module_name = Path(report['file']).name
    module = (module_folder / report['file']).read_bytes()
    if hashlib.sha256(module).hexdigest() != report['sha256']:
        raise ValueError('The module is not the one its report names')
    metadata = {each['constants']['program_id']: process_metadata.generate(each['constants']['program_id']) for each in builds}
    data, body = contents(module, metadata, [each['key'] for each in builds], version, module_name)
    text = signed(body, private)
    check(text, data, known['public_key'])
    out.mkdir(parents=True, exist_ok=True)
    (out / known['asset']).write_bytes(text)
    (out / payload_name(version)).write_bytes(data)
    return [known['asset'], payload_name(version)]


def verify(folder, root=ROOT):
    folder, known = Path(folder), channel(root)
    if not known['public_key']:
        raise ValueError(CHANNEL + ' names no key')
    text = (folder / known['asset']).read_bytes()
    named = json.loads(text.partition(b'\n')[2])
    return check(text, (folder / named['payload']['name']).read_bytes(), known['public_key'])


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest='command', required=True)
    key = commands.add_parser('new-key', help='make a signing key, and print the public half for ' + CHANNEL)
    key.add_argument('private', type=Path)
    made = commands.add_parser('make', help='write the signed file and the download for a module build')
    made.add_argument('--key', type=Path, required=True)
    made.add_argument('--version', required=True)
    made.add_argument('--module', type=Path, default=ROOT / 'build/module')
    made.add_argument('--out', type=Path, default=ROOT / 'build/update')
    checked = commands.add_parser('verify', help="check a folder's signed file and download with the repository's key")
    checked.add_argument('folder', type=Path)
    args = parser.parse_args()
    try:
        if args.command == 'new-key':
            print(new_key(args.private))
        elif args.command == 'make':
            print('\n'.join(make(args.module, args.out, args.key, args.version)))
        else:
            print('Tsuchi ' + verify(args.folder)['version'])
    except (ValueError, OSError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, str(error) + '\n')


if __name__ == '__main__':
    main()
