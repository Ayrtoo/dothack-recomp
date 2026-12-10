option(PS2X_ENABLE_LTO "Enable whole-program LTO/LTCG in Release builds" OFF)

include(CheckIPOSupported)
if(PS2X_ENABLE_LTO)
    check_ipo_supported(RESULT IPO_SUPPORTED OUTPUT IPO_ERROR)
else()
    set(IPO_SUPPORTED FALSE)
endif()

function(EnableFastReleaseMode TargetName)
    message("> Enabling optimization for: ${TargetName}")
    if(MSVC)
        target_compile_options(${TargetName} PRIVATE
            $<$<CONFIG:Release>:
                /O2 # speed
                /Ob2 # inline aggressively
                /Oi # intrinsics
                /Gy # function-level linking
                /Gw # global data in COMDAT
                /GF # string pooling
                /Zc:inline # remove unreferenced inline
                /fp:fast # fast math (graphics friendly)
                /DNDEBUG
                /arch:AVX2 # Advanced Vector Extensions 2
                /GS- # Disable Buffer Security Check (faster)
                /Qspectre- # Disable Spectre mitigations (faster)
            >
        )
        if(PS2X_ENABLE_LTO)
            target_compile_options(${TargetName} PRIVATE $<$<CONFIG:Release>:/GL>)
        endif()

        if(TARGET ${TargetName})
            target_link_options(${TargetName} PRIVATE
                $<$<CONFIG:Release>:
                    /OPT:REF # remove unreferenced
                    /OPT:ICF # fold identical COMDATs
                >
            )
            if(PS2X_ENABLE_LTO)
                target_link_options(${TargetName} PRIVATE $<$<CONFIG:Release>:/LTCG>)
            endif()
        endif()
    endif()

    if(IPO_SUPPORTED)
        set_property(TARGET ${TargetName} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    endif()
endfunction()
