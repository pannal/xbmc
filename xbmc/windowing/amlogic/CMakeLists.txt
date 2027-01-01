set(SOURCES WinSystemAmlogic.cpp
            VideoSyncAML.cpp
            DolbyVisionAML.cpp)

set(HEADERS AMLDeferredWork.h
            AMLHDMIRecovery.h
            AMLNativeTransaction.h
            WinSystemAmlogic.h
            VideoSyncAML.h
            DolbyVisionAML.h)

if(OPENGLES_FOUND)
  list(APPEND SOURCES AMLAFBCPresenter.cpp
                      WinSystemAmlogicGLESContext.cpp)
  list(APPEND HEADERS AMLAFBCPresenter.h
                      WinSystemAmlogicGLESContext.h)
endif()

core_add_library(windowing_Amlogic)
