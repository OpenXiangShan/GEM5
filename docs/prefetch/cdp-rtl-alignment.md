# KMHv3 prefetch and translation model

The KMHv3 profile models the finite prefetch queues and arbitration in
XiangShan and XSCache. Cache probes supply training and data events; gem5
continues to own cache coherence, address permissions and page-table memory
accesses. These mechanisms do not establish whole-core cycle equivalence.

## Prefetch behavior

KMHv3 enables FDIP by default with the classic L1I cache. `--disable-fdip`
disables it; `--no-pf` also prevents implicit enablement. An explicit L1I
prefetcher selection takes precedence over implicit FDIP selection.

The aligned L1 profile trains Stream on first-issued demand hits as well as
misses and first prefetch hits. Stream and Stride have separate feedback
pause state, with a 100,000-cycle backoff. RTL request-confidence metadata is
not propagated. Store training feeds PHT. The profile selects RTL table sizes
and replacement policies; Berti remains disabled unless explicitly enabled,
and uses measured request-to-refill latency when enabled.

Physical BOP trains and generates addresses in PA space and uses the appended
`HWP_PBOP` source identifier. Virtual BOP uses VA space. Legacy per-source
admission vectors remain accepted. The virtual BOP request buffer has 16
entries, a registered allocation/translation path and one retry after a TLB
miss. Receiver hints precede virtual BOP, physical BOP and CDP at output;
virtual BOP precedes CDP on the shared translation port.

With the sliced L2 wrapper, KMHv3 enables `cdp.rtl_align`, `rtl_tlb_port` and
`rtl_bop_buffer`. CDP uses finite training, detection and degree queues,
pipelined VPN/filter tables and a 16-entry send unit. An unaccepted CDP output
pulse retains its entry for another filter query. The wrapper supplies
bank-local arbitration and 32-entry overwrite queues. A prefetch rejected by
one slice does not globally block traffic to other slices.

`cdp.degree` defaults to 3 and supports 1 through 8. `cdp.rtl_read_only`
defaults to false; enabling it requests read permission while preserving the
hardware-prefetch command identity. It requires `cdp.rtl_align`. Dynamic
degree, accuracy-dependent alignment and coordinate mode are incompatible
with the RTL pipeline. The generic CDP pipeline and shared-port switches
default to false; the classic L2 configuration retains the queued CDP path.

## Translation controls

KMHv3 with sliced L2 limits data-prefetch walks and selects a seven-cycle,
sector-aware prefetch L2TLB refill. Generic TLB refill defaults remain one
cycle with sector refill disabled.

All additional MMU service switches default to false. Enable them with
`--param=system.cpu[0].mmu.<name>=True`, in the following dependency order:

1. `rtl_data_ptw_filter`: shared load/store/prefetch filters and arbitration.
2. `rtl_l2_ptw_service`: finite L2 query pipeline, miss queue and replay.
3. `rtl_l2_pte_prefetch`: internal next-line PTE requests using that service.
4. `rtl_l2_ptw_slots`: six indexed LLPTW slots, one upper walker and shared
   memory arbitration, retaining resources through raw-response selection.
5. `rtl_itlb_ptw_service`: instruction filter/repeater on the same service.

The service requires a shared walker, six LL slots and a 40-entry miss queue.
Set `enable_l1_direct_compression=True`, `l2_sector_refill=True` and
`l2_refill_latency=7` on each participating L1 TLB (`dtb`, `stb`, `ptb`,
and `itb` when shared). Invalid combinations fail during initialization.
The standalone
`ptb.rtl_prefetch_filter` is an alternative prefetch-only adapter and cannot
be combined with the shared data filters. Filtered paths require direct L1
TLB compression and reject unsupported two-stage translation. CPU hints wake
replay without prematurely completing a translation. Same-page fragments in
one instruction-fetch group share a lookup; permissions and callbacks remain
per fragment. FDIP retains pending bundles while the ITLB port is busy.

## Model boundaries

FDIP and demand fetch remain distinct translation clients. The model does not
reproduce ICache WayLookup metadata lifetime and reuse across FTQ entries,
redirects and refills. Beat-level refill hazards, exact PageTableCache
replacement timing, negative-PTE caching and OpenNCB packet timing remain
abstracted. Independent CPU event streams and DDR memory also differ from
RTL simulation environments. Functional validation of these paths does not
establish matching IPC, event counts or prefetch benefit.
