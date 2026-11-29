cmake_minimum_required(VERSION 3.20)
project(link_scraper VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()

add_library(scraper_core STATIC
    src/json.cpp
    src/http_client.cpp
    src/deobfuscator.cpp
    src/telegram_classifier.cpp
    src/reddit_scraper.cpp
    src/output_writer.cpp
    src/auto_runner.cpp
)

target_include_directories(scraper_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(WIN32)
    target_compile_definitions(scraper_core PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(scraper_core PUBLIC winhttp)
endif()

if(MSVC)
    target_compile_options(scraper_core PRIVATE /W4 /utf-8 /EHsc)
else()
    target_compile_options(scraper_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(link_scraper
    src/main.cpp
)
target_link_libraries(link_scraper PRIVATE scraper_core)
if(MSVC)
    target_compile_options(link_scraper PRIVATE /W4 /utf-8 /EHsc)
else()
    target_compile_options(link_scraper PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(link_scraper_tests
    tests/test_main.cpp
)
target_link_libraries(link_scraper_tests PRIVATE scraper_core)
if(MSVC)
    target_compile_options(link_scraper_tests PRIVATE /W4 /utf-8 /EHsc)
else()
    target_compile_options(link_scraper_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_test(NAME LinkScraperUnitTests COMMAND link_scraper_tests)
