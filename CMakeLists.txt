cmake_minimum_required(VERSION 3.21)

project(ODragonSeedNative VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# CommonLibSSE-NG (cloned by the workflow into extern/CommonLibSSE-NG)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(extern/CommonLibSSE-NG CommonLibSSE EXCLUDE_FROM_ALL)

find_package(nlohmann_json CONFIG REQUIRED)

add_library(${PROJECT_NAME} SHARED src/main.cpp)
set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "")

target_link_libraries(${PROJECT_NAME}
	PRIVATE
		CommonLibSSE::CommonLibSSE
		nlohmann_json::nlohmann_json
)

if(MSVC)
	target_compile_options(${PROJECT_NAME} PRIVATE /permissive- /Zc:preprocessor /Zc:__cplusplus /utf-8 /EHsc /MP)
endif()
