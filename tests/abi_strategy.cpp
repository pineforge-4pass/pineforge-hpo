#include <pineforge/pineforge.h>

extern "C" {

#if defined(PFH_PUBLIC_STRATEGY)
// This older library has only public names. Looking past the ABI probe would
// report a missing setter instead of the incompatible ABI.
#undef strategy_create
#undef strategy_free
PF_API int pf_abi_version() { return 7; }
PF_API pf_strategy_t strategy_create(const char*) { return nullptr; }
PF_API void strategy_free(pf_strategy_t) {}
#else
PF_API int pf_abi_version() { return PF_ABI_VERSION; }
PF_API pf_strategy_t strategy_create(const char*) { return new int(37); }
PF_API void strategy_free(pf_strategy_t strategy) { delete static_cast<int*>(strategy); }
PF_API void strategy_set_input(pf_strategy_t, const char*, const char*) {}
PF_API void strategy_set_override(pf_strategy_t, const char*, const char*) {}
PF_API const char* strategy_get_last_error(pf_strategy_t) { return ""; }

PF_API void run_backtest_full(pf_strategy_t strategy, pf_bar_t*, int count,
                              const char*, const char*, int, int,
                              pf_magnifier_distribution_t, pf_report_t* report) {
    report->total_trades = *static_cast<int*>(strategy) + count;
}

#if defined(PFH_PUBLIC_REPORT_FREE)
// A public export must not satisfy the required tagged lookup.
#undef report_free
#endif
PF_API void report_free(pf_report_t*) {}
#endif

}  // extern "C"
