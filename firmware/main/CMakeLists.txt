idf_component_register(
    SRCS "main.c" "board.c" "display.c" "audio.c" "wifi.c" "gemini.c" "settings.c"
    INCLUDE_DIRS "."
)

if(DEFINED ENV{GEMINI_API_KEY})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE "GEMINI_API_KEY=\"$ENV{GEMINI_API_KEY}\"")
endif()
