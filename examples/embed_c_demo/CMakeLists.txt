add_executable(sendspin_embed_c_demo main.c)

set_target_properties(sendspin_embed_c_demo PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(sendspin_embed_c_demo PRIVATE -Wall -Wextra)
    if(ENABLE_WERROR)
        target_compile_options(sendspin_embed_c_demo PRIVATE -Werror)
    endif()
endif()

target_link_libraries(sendspin_embed_c_demo PRIVATE sendspin)
