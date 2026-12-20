add_executable(neodesk-hostd main.cpp)
target_link_libraries(neodesk-hostd PRIVATE Neodesk::hostd Neodesk::ipc)
