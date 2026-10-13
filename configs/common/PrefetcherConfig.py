import m5
from m5.objects import *
from common.Caches import *
from common import ObjectList
from m5.objects.Prefetcher import XSPhysicalSmallBOP, XSVirtualLargeBOP


def _get_hwp(hwp_option):
    if hwp_option == None:
        return NULL
    hwpClass = ObjectList.hwp_list.get(hwp_option)
    return hwpClass()

def _add_l1_temporal(prefetcher, cpu, cache_level, options):
    if cache_level != 'l1d' or not getattr(options, 'l1d_enable_tp', False):
        return prefetcher
    if isinstance(prefetcher, TemporalPrefetcher):
        return prefetcher
    temporal = TemporalPrefetcher(training_cpu=cpu)
    if prefetcher == NULL:
        return temporal
    composite = prefetcher if isinstance(prefetcher, XSCompositePrefetcher) else None
    if isinstance(prefetcher, MultiPrefetcher):
        composite = next((child for child in prefetcher.prefetchers
                          if isinstance(child, XSCompositePrefetcher)), None)
    if composite is not None:
        # Keep the existing cache and downstream connections on XSComposite.
        # TP keeps cache probes for demand queue cleanup and useful feedback.
        # The composite forwards load training and cache callback feedback.
        composite.tp = temporal
        composite.enable_tp = True
        return prefetcher
    if isinstance(prefetcher, MultiPrefetcher):
        children = list(prefetcher.prefetchers) + [temporal]
        prefetcher.clear_child('prefetchers')
        prefetcher.prefetchers = children
        return prefetcher
    combined = MultiPrefetcher(prefetchers=[prefetcher, temporal])
    if cpu != NULL:
        combined.registerTLB(cpu.mmu.dtb, cpu.mmu.functional)
    return combined


def create_prefetcher(cpu, cache_level, options):
    prefetcher_attr = '{}_hwp_type'.format(cache_level)
    prefetcher_name = ''
    prefetcher = NULL
    if hasattr(options, prefetcher_attr):
        prefetcher_name = getattr(options, prefetcher_attr)
        prefetcher = _get_hwp(prefetcher_name)
        print(f"create_prefetcher at {cache_level}: {prefetcher_name}")

    if prefetcher == NULL:
        return _add_l1_temporal(prefetcher, cpu, cache_level, options)

    if cpu != NULL:
        prefetcher.registerTLB(cpu.mmu.dtb, cpu.mmu.functional)

    if prefetcher_name == 'TemporalPrefetcher':
        if cache_level != 'l1d':
            m5.util.fatal('TemporalPrefetcher is supported only on L1 DCache')
        prefetcher.training_cpu = cpu
        return prefetcher

    if prefetcher_name == 'LLDPrefetcher':
        if cache_level == 'l1d':
            prefetcher.training_cpu = cpu
        return _add_l1_temporal(prefetcher, cpu, cache_level, options)

    if prefetcher_name == 'MultiPrefetcher':
        for child in prefetcher.prefetchers:
            if hasattr(child, 'training_cpu'):
                child.training_cpu = cpu if cache_level == 'l1d' else NULL
            if hasattr(child, 'enable_lldp'):
                child.enable_lldp = (options.l1d_enable_lldp
                    if cache_level == 'l1d' else options.l2_enable_lldp)

    if prefetcher_name == 'XSCompositePrefetcher':
        prefetcher.enable_lldp = options.l1d_enable_lldp
        if prefetcher.enable_lldp:
            prefetcher.lldp.training_cpu = cpu
        if options.l1d_enable_spp:
            prefetcher.enable_spp = True
        if options.l1d_enable_cplx:
            prefetcher.enable_cplx = True
        prefetcher.pht_pf_level = 2 if options.kmh_align else options.pht_pf_level
        prefetcher.short_stride_thres = options.short_stride_thres
        prefetcher.enable_temporal = not options.kmh_align
        prefetcher.fuzzy_stride_matching = False
        prefetcher.stream_pf_ahead = True

        prefetcher.enable_bop = False
        prefetcher.bop_large.delay_queue_enable = True
        prefetcher.bop_large.bad_score = 10
        prefetcher.bop_small.delay_queue_enable = True
        prefetcher.bop_small.bad_score = 5

        prefetcher.queue_size = 128
        prefetcher.max_prefetch_requests_with_pending_translation = 128
        prefetcher.region_size = 64*16  # 64B * blocks per region

        prefetcher.berti.use_byte_addr = True
        prefetcher.berti.aggressive_pf = False
        prefetcher.berti.trigger_pht = True

        if options.ideal_cache:
            prefetcher.stream_pf_ahead = False
        if options.kmh_align:
            prefetcher.enable_berti = False
            prefetcher.enable_sstride = True
            prefetcher.enable_activepage = False
            prefetcher.enable_pht = True
            prefetcher.enable_xsstream = True

    if hasattr(prefetcher, 'enable_lldp') and cache_level in ('l2', 'l2_wrapper'):
        prefetcher.enable_lldp = options.l2_enable_lldp

    if cache_level == 'l2':
        if options.classic_l2:
            if hasattr(prefetcher, 'enable_bop'):
                prefetcher.enable_bop = True
            if options.kmh_align:
                assert prefetcher_name == 'L2CompositeWithWorkerPrefetcher'
                prefetcher.enable_cmc = True
                prefetcher.enable_bop = True
                prefetcher.enable_cdp = False
                prefetcher.enable_despacito_stream = False
                prefetcher.bop_large = XSVirtualLargeBOP(is_sub_prefetcher=True,enable_adaptoffset=False)
                prefetcher.bop_small = XSPhysicalSmallBOP(is_sub_prefetcher=True,enable_adaptoffset=False)
            if options.l1_to_l2_pf_hint:
                prefetcher.queue_size = 64
                prefetcher.max_prefetch_requests_with_pending_translation = 128
        else:
            assert prefetcher_name == 'PrefetcherForwarder'

    if cache_level == 'l2_wrapper':
        if not options.classic_l2:
            if hasattr(prefetcher, 'enable_bop'):
                prefetcher.enable_bop = True
            if options.kmh_align:
                assert prefetcher_name == 'L2CompositeWithWorkerPrefetcher'
                prefetcher.enable_cmc = True
                prefetcher.enable_bop = True
                prefetcher.enable_cdp = False
                prefetcher.enable_despacito_stream = False
                prefetcher.bop_large = XSVirtualLargeBOP(is_sub_prefetcher=True,enable_adaptoffset=False)
                prefetcher.bop_small = XSPhysicalSmallBOP(is_sub_prefetcher=True,enable_adaptoffset=False)
            if options.l1_to_l2_pf_hint:
                prefetcher.queue_size = 64
                prefetcher.max_prefetch_requests_with_pending_translation = 128

    if cache_level == 'l3':
        if options.l2_to_l3_pf_hint:
            prefetcher.queue_size = 64
            prefetcher.max_prefetch_requests_with_pending_translation = 128

    return _add_l1_temporal(prefetcher, cpu, cache_level, options)
