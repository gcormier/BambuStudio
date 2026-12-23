# Standalone protocol self test of the built-in MCP server core and transports.
# It only needs nlohmann::json and the Boost headers, not the slicer libraries.
# The end-to-end tests against a real binary are the Python scripts of this directory:
#   test_mcp_protocol.py <mcp_selftest binary>
#   test_mcp_headless.py <bambu-studio binary>
#   test_mcp_gui.py <url> [token]
find_package(Threads REQUIRED)

add_executable(mcp_selftest
    mcp_selftest.cpp
    ${PROJECT_SOURCE_DIR}/src/slic3r/MCP/McpServer.cpp
    ${PROJECT_SOURCE_DIR}/src/slic3r/MCP/McpStdio.cpp
    ${PROJECT_SOURCE_DIR}/src/slic3r/MCP/McpHttp.cpp
)
target_include_directories(mcp_selftest PRIVATE ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/src/slic3r/MCP)
target_link_libraries(mcp_selftest PRIVATE boost_headeronly Threads::Threads)
if (WIN32)
    target_link_libraries(mcp_selftest PRIVATE ws2_32 mswsock)
endif ()

add_test(NAME mcp_selftest COMMAND mcp_selftest)
