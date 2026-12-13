poyo_library(poyo_base SOURCES
  fatal.cpp
  hash.cpp
  cpu_features.cpp
)
target_compile_definitions(poyo_base PUBLIC POYO_WIIU=$<BOOL:${POYO_WIIU}>)
