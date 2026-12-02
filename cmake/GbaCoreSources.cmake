# Platform-neutral C++17 runtime sources used by the desktop and Android hosts.
# Desktop-only harnesses and diagnostics are listed by the desktop build.
set(GBA_CORE_RUNTIME_SOURCES)
foreach(source IN ITEMS
    android_core_bridge.cpp
    android_runtime.cpp
    apu.cpp
    arm7tdmi.cpp
    bios.cpp
    core_scheduler.cpp
    core_session.cpp
    dma_controller.cpp
    interrupt_controller.cpp
    io_registers.cpp
    keypad.cpp
    memory_bus.cpp
    ppu_background.cpp
    ppu_renderer.cpp
    ppu_sprites.cpp
    ppu_timing.cpp
    save_state_codec.cpp
    timers.cpp
    wait_state_control.cpp
)
    list(APPEND GBA_CORE_RUNTIME_SOURCES "${CMAKE_CURRENT_LIST_DIR}/../src/core/${source}")
endforeach()
