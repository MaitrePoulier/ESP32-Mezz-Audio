idf_component_register(SRCS "minimp3.c" INCLUDE_DIRS "include")
# Speed first: the decoder runs on core 0 next to the audio output
target_compile_options(${COMPONENT_LIB} PRIVATE -O3)
