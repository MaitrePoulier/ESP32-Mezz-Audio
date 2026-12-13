# stb_image (Sean Barrett, public domain or MIT): software JPEG fallback of the cover art (see stb_image.c)
idf_component_register(SRCS "stb_image.c" INCLUDE_DIRS "include" REQUIRES heap)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-unused-function -Wno-unused-but-set-variable -Wno-unused-value)
