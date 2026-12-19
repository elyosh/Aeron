/*
 * The library that aeron_update_selftest loads from its install folder
 * (update_selftest.c). Windows doesn't let a program replace a library
 * that is loaded, so the self-test shows that the updater moves it instead.
 */

#ifdef _WIN32
__declspec(dllexport)
#endif
int aeron_update_selftest_value(void) {
	return 42;
}
