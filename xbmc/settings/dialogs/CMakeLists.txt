set(SOURCES GUIDialogContentSettings.cpp
            GUIDialogEqualizer.cpp
            GUIDialogLibExportSettings.cpp
            GUIDialogSettingsBase.cpp
            GUIDialogSettingsManagerBase.cpp
            GUIDialogSettingsManualBase.cpp)

set(HEADERS GUIDialogContentSettings.h
            GUIDialogEqualizer.h
            GUIDialogLibExportSettings.h
            GUIDialogSettingsBase.h
            GUIDialogSettingsManagerBase.h
            GUIDialogSettingsManualBase.h)

core_add_library(settings_dialogs)
