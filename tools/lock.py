"""Brings schema/abi.lock up to date with the schema.

    python tools/lock.py            writes the lock
    python tools/lock.py --release  marks it released and freezes version history

The lock records where each service is in the table a compiled mod is handed, and where each
function and event is in its service's table. See tools/gen/lock.py.
"""
import argparse
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))

from gen import lock, schema  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--release', action='store_true')
    args = parser.parse_args()
    folder = ROOT / 'schema'
    before = lock.read(folder)
    described = schema.load(folder, use_lock=False)
    after = lock.grown(described, before)
    if args.release:
        after['released'] = True
    lock.apply(described, after)
    lock.write(folder, after)
    members = sum(len(members) for members in after['tables'].values())
    print(f"schema/{lock.NAME}: {len(after['services'])} services, {members} members, "
          f"{'released' if after['released'] else 'not released'}")


if __name__ == '__main__':
    main()
