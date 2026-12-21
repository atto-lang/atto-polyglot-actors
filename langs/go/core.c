// cgo compiles every .c file in the package directory: this pulls in the
// shared native core so `go build` needs no prebuilt library.
#include "../../src/actor.c"
