cmake_minimum_required(VERSION 3.10)
project(BankingSystem C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(server
    src/server.c
    src/auth.c
    src/customer.c
    src/employee.c
    src/manager.c
    src/admin.c
    src/utils.c
    src/session_manager.c
    src/transaction.c
)
target_include_directories(server PRIVATE include)
target_link_libraries(server PRIVATE pthread)

add_executable(client src/client.c)
target_include_directories(client PRIVATE include)
