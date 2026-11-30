/* Leak detection is not the bug class this target is fuzzed for (SPEC §6.2 item 15):
 * smenu keeps most of its allocations until exit(). ASan and UBSan stay fully on. */
int __lsan_is_turned_off(void) { return 1; }
