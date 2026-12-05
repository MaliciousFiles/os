/* Built with the host's real Linux libc/toolchain, not the course libc. */
static __thread int counter = 17;
int mc_tls_next(void) { return ++counter; }
