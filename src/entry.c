/* Tiny process entry point; the real main lives in main.c and is linked from
 * liblws.so so the binary itself only depends on the bundled library chain. */
#include <stddef.h>

int lws_main(int argc, char **argv);

int main(int argc, char **argv) { return lws_main(argc, argv); }
