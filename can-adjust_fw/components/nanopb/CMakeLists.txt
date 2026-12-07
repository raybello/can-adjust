idf_component_register(SRCS "pb_common.c" "pb_encode.c" "pb_decode.c" INCLUDE_DIRS ".")
target_compile_definitions(${COMPONENT_LIB} PUBLIC PB_FIELD_32BIT=1)
