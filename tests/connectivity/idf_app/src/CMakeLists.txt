idf_component_register(SRCS "compile.cpp" REQUIRES connectivity)
target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_17)
