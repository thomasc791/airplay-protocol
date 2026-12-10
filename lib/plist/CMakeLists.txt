add_library(plist STATIC plist.cpp)
target_include_directories(plist PUBLIC include)
target_link_libraries(plist PUBLIC bytes)
