set(pcmanfm_SRCS
    application.cpp
    pcmanfm.cpp
    mainwindow.cpp
    tabpage.cpp
    tabbar.cpp
    statusbar.cpp
    view.cpp
    launcher.cpp
    preferencesdialog.cpp
    xdgdir.cpp
    desktoppreferencesdialog.cpp
    desktopwindow.cpp
    autorundialog.cpp
    connectserverdialog.cpp
    settings.cpp
    bulkrename.cpp
    desktopentrydialog.cpp
    previewpane.cpp
    ebookreader.cpp
)

qt6_add_dbus_adaptor(pcmanfm_DBUS_SRCS
    org.pcmanfm.Application.xml
    application.h
    PCManFM::Application
    applicationadaptor
    ApplicationAdaptor
)

qt6_add_dbus_adaptor(pcmanfm_DBUS_SRCS
    org.freedesktop.FileManager1.xml
    application.h
    PCManFM::Application
    applicationadaptorfreedesktopfilemanager
    ApplicationAdaptorFreeDesktopFileManager
)

# qt6_add_dbus_adaptor() already generated the moc files. It also marked the
# files with SKIP_AUTOMOC but we still need to mark them with SKIP_AUTOGEN.
# TODO: Check if this behaviour is a CMake bug.
set_source_files_properties(${pcmanfm_DBUS_SRCS} PROPERTIES SKIP_AUTOGEN ON)

set(pcmanfm_UIS
    main-win.ui
    about.ui
    shortcuts.ui
    preferences.ui
    desktop-preferences.ui
    desktop-folder.ui
    autorun.ui
    connect.ui
    bulk-rename.ui
    desktopentrydialog.ui
)

# add translation for pcmanfm-qt
lxqt_translate_ts(QM_FILES
    UPDATE_TRANSLATIONS ${UPDATE_TRANSLATIONS}
    SOURCES ${pcmanfm_SRCS} ${pcmanfm_UIS}
    INSTALL_DIR "${CMAKE_INSTALL_DATADIR}/${PROJECT_NAME}/translations"
)

# translate desktop entry files for pcmanfm-qt and desktop preferences
lxqt_translate_desktop(DESKTOP_FILES
    SOURCES
        pcmanfm-qt.desktop.in
        pcmanfm-qt-desktop-pref.desktop.in
    USE_YAML
)

add_executable(pcmanfm-qt
    ${pcmanfm_SRCS}
    ${pcmanfm_DBUS_SRCS}
    ${pcmanfm_UIS}
    ${QM_FILES}
    ${DESKTOP_FILES}
)

target_compile_definitions(pcmanfm-qt
    PRIVATE
        PCMANFM_DATA_DIR="${CMAKE_INSTALL_PREFIX}/share/pcmanfm-qt"
        PCMANFM_QT_VERSION="${PCMANFM_QT_VERSION}"
        LIBFM_DATA_DIR="${PKG_FM_PREFIX}/share/libfm"
)

target_link_libraries(pcmanfm-qt
    Qt6::Widgets
    Qt6::DBus
    LayerShellQtInterface
    fm-qt6
)

# Optional PDF rendering for the preview pane. Without poppler-qt6 the pane
# still previews text files and shows a notice for PDFs.
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(POPPLER_QT6 IMPORTED_TARGET poppler-qt6)
endif()
if(POPPLER_QT6_FOUND)
    target_compile_definitions(pcmanfm-qt PRIVATE HAVE_POPPLER)
    target_link_libraries(pcmanfm-qt PkgConfig::POPPLER_QT6)
else()
    message(STATUS "poppler-qt6 not found: PDF preview disabled")
endif()

# Optional e-book previews: EPUB needs libarchive, MOBI/AZW needs libmobi.
if(PKG_CONFIG_FOUND)
    pkg_check_modules(LIBARCHIVE IMPORTED_TARGET libarchive)
    pkg_check_modules(LIBMOBI IMPORTED_TARGET libmobi)
endif()
if(LIBARCHIVE_FOUND)
    target_compile_definitions(pcmanfm-qt PRIVATE HAVE_LIBARCHIVE)
    target_link_libraries(pcmanfm-qt PkgConfig::LIBARCHIVE)
else()
    message(STATUS "libarchive not found: EPUB preview disabled")
endif()
if(LIBMOBI_FOUND)
    target_compile_definitions(pcmanfm-qt PRIVATE HAVE_LIBMOBI)
    target_link_libraries(pcmanfm-qt PkgConfig::LIBMOBI)
else()
    message(STATUS "libmobi not found: MOBI/AZW preview disabled")
endif()

install(TARGETS pcmanfm-qt RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# install a desktop entry file for pcmanfm-qt and desktop preferences
install(FILES ${DESKTOP_FILES} DESTINATION "${CMAKE_INSTALL_DATADIR}/applications"
)

# prevent the generated files from being deleted during make clean
set_directory_properties(PROPERTIES CLEAN_NO_CUSTOM true)
