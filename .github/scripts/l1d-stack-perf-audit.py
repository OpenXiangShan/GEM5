"""Read only the four frozen 0.3C archives; export selected existing stats."""
import csv
import json
import os
import re
import shutil
from pathlib import Path

ROOT = Path('/nfs/home/share/gem5_ci/performance_data').resolve()
PROFILE = 'spec06-rva23-novec-gcc16-0.3c'
NAMES = ('main', 'pr1351', 'pr1394', 'pr1433')
EXPECTED = ('3a4f35df5', '1612701a8', 'cb2f79ebc', 'cff265fbb')
STATS = {
    'insts': 'simInsts',
    'cycles': 'system.cpu.numCycles',
    'pfq_dequeued': 'system.cpu.dcache.prefetcher.pfDequeued',
    'pf_useful': 'system.cpu.dcache.prefetcher.pfUseful',
    'pf_removed_demand': 'system.cpu.dcache.prefetcher.pfRemovedDemand',
    'pf_removed_full': 'system.cpu.dcache.prefetcher.pfRemovedFull',
    'pf_hit_cache': 'system.cpu.dcache.prefetcher.pfHitInCache',
    'pf_hit_mshr': 'system.cpu.dcache.prefetcher.pfHitInMSHR',
    'pf_hit_wb': 'system.cpu.dcache.prefetcher.pfHitInWB',
    'pf_mshr_misses': 'system.cpu.dcache.HardPFReq.mshrMisses::total',
    'demand_mshr_misses': 'system.cpu.dcache.demandMshrMisses::total',
    'tag_rejections': 'system.cpu.dcache.loadTagReadFails',
    'mshr_arb_fail': 'system.cpu.dcache.MSHRArbFails',
    'mainpipe_refill_enter': 'system.cpu.lsq.dcacheMainPipeRefillEnter',
    'mainpipe_store_enter': 'system.cpu.lsq.dcacheMainPipeStoreEnter',
    'mainpipe_store_blocked_tag': 'system.cpu.lsq.dcacheMainPipeStoreBlockedByTagWrite',
    'mainpipe_store_blocked_set': 'system.cpu.lsq.dcacheMainPipeStoreBlockedBySet',
    'mainpipe_s1_backpressure': 'system.cpu.lsq.dcacheMainPipeBlockedByS1Backpressure',
}
KEYS = {v: k for k, v in STATS.items()}


def counters(path):
    active = None
    last = None
    with path.open(errors='replace') as f:
        for line in f:
            if 'Begin Simulation Statistics' in line:
                active = {}
            elif 'End Simulation Statistics' in line:
                if active is not None:
                    last = active
                active = None
            elif active is not None:
                items = line.split(maxsplit=2)
                if len(items) >= 2 and items[0] in KEYS:
                    key = KEYS[items[0]]
                    assert key not in active, (path, key)
                    active[key] = int(items[1])
    assert last and last.get('insts', 0) > 0 and last.get('cycles', 0) > 0, path
    return last


def main():
    sources = json.loads(os.environ['AUDIT_SOURCES'])
    assert tuple(sources) == NAMES, sources.keys()
    expected_files = expected_config = None
    for label, sha_prefix in zip(NAMES, EXPECTED, strict=True):
        item = sources[label]
        source = Path(item['archive']).resolve(strict=True)
        assert source.is_relative_to(ROOT) and source.parent.name == PROFILE, source
        meta = dict(line.split(': ', 1) for line in (source/'metadata.txt').read_text().splitlines() if ': ' in line)
        assert meta['commit'] == item['sha'] and meta['commit'].startswith(sha_prefix), meta
        assert int(meta['workflow_run_id']) == int(item['id']), meta
        assert meta['coverage'] == 'Scorable 145/145 selected workloads.', meta
        assert meta['benchmark_type'] == PROFILE and meta['config_path'] == 'configs/example/kmhv3.py', meta
        comparison = tuple(meta[key] for key in ('benchmark_type', 'config_path', 'checkpoint_root', 'extra_args', 'ref_so'))
        manifest = tuple((source/name).read_bytes() for name in ('checkpoints.lst', 'passed.lst', 'cluster.json'))
        if expected_files is None:
            expected_files, expected_config = manifest, comparison
        assert (manifest, comparison) == (expected_files, expected_config), (label, comparison)
        selected = manifest[0].decode().splitlines()
        passed = manifest[1].decode().splitlines()
        assert len(selected) == len(passed) == len(set(passed)) == 145, label
        target = Path('audit')/label
        target.mkdir(parents=True, exist_ok=True)
        for name in ('checkpoints.lst', 'passed.lst', 'cluster.json', 'metadata.txt', 'score.txt'):
            shutil.copyfile(source/name, target/name)
        counts = {key: 0 for key in STATS}
        with (target/'counters.csv').open('w', newline='') as f:
            writer = csv.DictWriter(f, fieldnames=('slice', *STATS))
            writer.writeheader()
            for name in passed:
                assert re.fullmatch(r'[\w.-]+', name), name
                row = counters(source/'spec_all'/name/'m5out/stats.txt')
                assert abs(row['insts'] - 20_000_000) <= 256, (label, name, row['insts'])
                for key in row:
                    counts[key] += 1
                writer.writerow(dict(slice=name, **row))
        print(f'{label}: 145 matched slices; field coverage {counts}', flush=True)


if __name__ == '__main__':
    main()