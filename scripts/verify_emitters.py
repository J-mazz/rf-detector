#!/usr/bin/env python3
"""Exercise emitter-class packs and event labels through the actual CLI."""
import argparse
import csv
import math
from pathlib import Path
import random
import struct
import subprocess
import tempfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('executable', type=Path)
a = p.parse_args()
exe = str(a.executable.resolve())


def run(args, expect=0):
    r = subprocess.run([exe, *args], capture_output=True, text=True, timeout=60)
    assert r.returncode == expect, (args, r.returncode, r.stderr)
    return r


def events(root, capture, name, extra):
    out = root / name
    run(['--input', str(capture), '--no-lock', '--events', str(out), *extra])
    with out.open() as f:
        rows = list(csv.DictReader(f))
    assert rows, 'fixture produced no observations'
    return rows


with tempfile.TemporaryDirectory(prefix='rf-emitters-check-') as tmp:
    root = Path(tmp)
    # Tone at +1.92 MHz from the 800 MHz default center: 801.92 MHz, inside
    # the 700 MHz public safety narrowband allocation (799-805 MHz).
    capture = root / 'fixture.sc16'
    rng = random.Random(90210)
    with capture.open('wb') as f:
        for k in range(147456):
            phase = 2 * math.pi * (512 / 8192) * k
            amplitude = 2000 if 49152 <= k < 98304 else 0
            f.write(struct.pack('<hh', round(rng.uniform(-120, 120) + amplitude * math.cos(phase)),
                                round(rng.uniform(-120, 120) + amplitude * math.sin(phase))))

    rows = events(root, capture, 'default.csv', [])
    for row in rows:
        assert abs(float(row["frequency_hz"]) - 801.92e6) < 100e3, row
        assert row['classes'] == 'le.lmr.700:1.000', row

    # Empty registry: same observations, no labels.
    bare = events(root, capture, 'bare.csv', ['--no-default-emitters'])
    assert [r['classes'] for r in bare] == [''] * len(bare)
    strip = lambda rs: [{k: v for k, v in r.items() if k != 'classes'} for r in rs]
    assert strip(bare) == strip(rows), 'labels changed detection output'

    # A custom pack adds a narrower class that outranks the default one.
    pack = root / 'site.pack'
    pack.write_text('# site survey\nsite.repeater primary land_mobile_radio 1 801.9M:801.95M Local repeater\n')
    custom = events(root, capture, 'custom.csv', ['--emitters', str(pack)])
    for row in custom:
        keys = [item.split(':')[0] for item in row['classes'].split(';')]
        assert keys == ['site.repeater', 'le.lmr.700'], row
        weights = [float(item.split(':')[1]) for item in row['classes'].split(';')]
        assert weights[0] > weights[1] and abs(sum(weights) - 1) < 0.002, row

    # Listing round-trips through a pack file.
    listing = run(['--list-emitters']).stdout
    assert listing.startswith('# key tier family prior_weight ranges label\n')
    lines = [l for l in listing.splitlines() if not l.startswith('#')]
    assert len(lines) > 30 and lines[0].startswith('le.') and ' primary ' in lines[0]
    dumped = root / 'dump.pack'
    dumped.write_text(listing)
    assert run(['--no-default-emitters', '--emitters', str(dumped), '--list-emitters']).stdout == listing
    assert run(['--no-default-emitters', '--list-emitters']).stdout == '# key tier family prior_weight ranges label\n'
    assert run(['--emitters', str(pack), '--list-emitters']).stdout.splitlines()[-1].startswith('site.repeater ')

    # Pack errors are setup failures with the file and line, before any output is created.
    bad = root / 'bad.pack'
    bad.write_text('ok.one primary other 1 1M:2M fine\nok.two primary other 1 3M:2M reversed\n')
    out = root / 'never.csv'
    r = run(['--emitters', str(bad), '--events', str(out), '--no-lock'], 2)
    assert f'emitter pack {bad} line 2: invalid frequency range' in r.stderr, r.stderr
    assert not out.exists()
    r = run(['--emitters', str(root / 'missing.pack'), '--list-emitters'], 2)
    assert 'No such file or directory' in r.stderr, r.stderr
    dup = root / 'dup.pack'
    dup.write_text('le.lmr.700 primary other 1 1M:2M clash\n')
    assert 'line 1: duplicate key' in run(['--emitters', str(dup), '--list-emitters'], 2).stderr
    assert run(['--no-default-emitters', '--emitters', str(dup), '--list-emitters']).returncode == 0
    run(['--emitters'], 2)
    run(['--emitters', str(pack)] * 17 + ['--list-emitters'], 2)
    # Sixteen distinct packs are accepted.
    packs = []
    for i in range(16):
        q = root / f'p{i}.pack'
        q.write_text(f'p.{i} background other 1 {i + 1}M:{i + 2}M pack {i}\n')
        packs += ['--emitters', str(q)]
    assert len(run([*packs, '--no-default-emitters', '--list-emitters']).stdout.splitlines()) == 17
    assert 'emitter class pack' in run(['--help']).stdout
print('verify_emitters: PASS')
