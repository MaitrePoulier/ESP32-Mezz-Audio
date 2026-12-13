# dr_flac by David Reid (github.com/mackron/dr_libs), public domain (Unlicense) or MIT No Attribution, see LICENSE.
# include/dr_flac.h is the unmodified file of commit 09e1d68709127b32e74c0029e04198df6ee0b4b2 (2026-11-16).
idf_component_register(SRCS "dr_flac.c" INCLUDE_DIRS "include" REQUIRES heap)
# Speed first: the decoder runs on core 0 next to the audio output
target_compile_options(${COMPONENT_LIB} PRIVATE -O3 -Wno-unused-function -Wno-unused-variable)
