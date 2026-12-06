"""Export last complete stats section for matched fixed-O3 SPEC06 slices."""
import csv
import re
import sys
from decimal import Decimal
from pathlib import Path

FIELDS = {
    'l1d_pf_issued': r'\.dcache\.prefetcher(?:\.[^.]+)*\.pfIssued',
    'l1d_pf_useful': r'\.dcache\.prefetcher(?:\.[^.]+)*\.pfUseful',
    'l1d_pfq_squashed': r'\.dcache\.prefetcher(?:\.[^.]+)*\.pfRemovedDemand',
    'l1d_pfq_full_evictions': r'\.dcache\.prefetcher(?:\.[^.]+)*\.pfRemovedFull',
    'l1d_pf_hit_cache': r'\.dcache\.prefetcher(?:\.[^.]+)*\.pfHitInCache',
    'l1d_pf_hit_mshr': r'\.dcache\.prefetcher(?:\.[^.]+)*\.pfHitInMSHR',
    'l1d_pf_hit_write_buffer': r'\.dcache\.prefetcher(?:\.[^.]+)*\.pfHitInWB',
    'l1d_hwpf_new_mshr': r'\.dcache\.HardPFReq\.mshrMisses::total',
    'l1d_demand_mshr_miss': r'\.dcache\.demandMshrMisses::total',
    'l1d_demand_miss': r'\.dcache\.demandMisses::total',
    'mainpipe_pfq_dequeue': r'\.dcache\.mainPipePfDequeue',
    'mainpipe_s0_accept': r'\.dcacheMainPipePrefetchS0Accept',
    'mainpipe_s2_attempt': r'\.dcache\.mainPipePfS2Attempts',
    'mainpipe_s2_capacity_reject': r'\.dcache\.mainPipePfS2CapacityReject',
    'mainpipe_s2_bandwidth_reject': r'\.dcache\.mainPipePfS2BandwidthReject',
    'mainpipe_new_mshr': r'\.dcache\.mainPipePfNewMSHR',
    'sim_insts': r'^simInsts',
    'cycles': r'\.cpu\.numCycles',
    'refill_s0_accept': r'\.dcacheMainPipeRefillEnter',
    'store_s0_accept': r'\.dcacheMainPipeStoreEnter',
    'refill_blocked': r'\.dcacheMainPipeRefillBlocked',
    'store_blocked_refill': r'\.dcacheMainPipeStoreBlockedByRefill',
    'store_blocked_set': r'\.dcacheMainPipeStoreBlockedBySet',
    'store_blocked_tag': r'\.dcacheMainPipeStoreBlockedByTagWrite',
    'mainpipe_s1_backpressure': r'\.dcacheMainPipeBlockedByS1Backpressure',
    'legacy_tag_denials': r'\.dcache\.loadTagReadFails',
    'load_tag_write_conflicts': r'\.dcache\.loadTagWriteConflicts',
    'mshr_arb_fail': r'\.dcache\.MSHRArbFails',
}

def metrics(path, instrumented):
    text=path.read_text()
    blocks=re.findall(r'Begin Simulation Statistics[^\n]*\n(.*?)\n-+\s*End Simulation Statistics',text,re.S)
    if not blocks:
        raise ValueError(f'No complete stats dump: {path}')
    stats={k: Decimal(v) for line in blocks[-1].splitlines() if (m:=re.match(r'^\s*(\S+)\s+([+-]?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)(?=\s|$)',line)) for k,v in [m.groups()]}
    result={}
    for field,pat in FIELDS.items():
        if field.startswith('mainpipe_') and not instrumented:
            result[field]=''
            continue
        vals=[int(v) for k,v in stats.items() if re.search(pat+'$',k)]
        if (field.startswith('mainpipe_') or field=='sim_insts') and len(vals)!=1:
            raise ValueError(f'{path}: {field} expected one stat, got {len(vals)}')
        result[field]=sum(vals) if vals else ''
    return result

def names(run):
    points=(run/'passed.lst').read_text().splitlines()
    assert len(points)==len(set(points))==145, (run,len(points))
    return set(points)

def main():
    baseline,candidate,out=map(Path,sys.argv[1:])
    assert names(baseline)==names(candidate), 'Mismatched slice names'
    out.mkdir(parents=True,exist_ok=True)
    rows=[]
    for label,run in (('baseline',baseline),('instrumented',candidate)):
        for sl in sorted(names(run)):
            rows.append({'version':label,'program':sl.split('_')[0], 'slice':sl, **metrics(run/'spec_all'/sl/'m5out'/'stats.txt',label=='instrumented')})
    with (out/'prefetch-per-slice.csv').open('w',newline='') as f:
        writer=csv.DictWriter(f,fieldnames=list(rows[0])); writer.writeheader(); writer.writerows(rows)

if __name__=='__main__':
    main()
