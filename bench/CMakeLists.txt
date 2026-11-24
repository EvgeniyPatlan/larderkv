add_executable(larderkv-spike spike.cc)
target_link_libraries(larderkv-spike PRIVATE larderkv_core)
larderkv_defaults(larderkv-spike)
