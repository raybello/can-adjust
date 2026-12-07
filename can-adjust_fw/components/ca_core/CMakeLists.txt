# Portable firmware core. The same sources build natively in host/ for tests and the simulator.
file(GLOB CA_CORE_SRCS "src/*.c" "src/proto/*.c")
idf_component_register(SRCS ${CA_CORE_SRCS}
                       INCLUDE_DIRS "include" "src/proto"
                       REQUIRES nanopb mbedtls)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-parameter -Wno-missing-field-initializers -Wno-format-truncation)
