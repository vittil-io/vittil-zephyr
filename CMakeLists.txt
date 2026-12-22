# Vittil for Zephyr. Added to an application by one entry in its west.yml (or
# ZEPHYR_EXTRA_MODULES) and CONFIG_VITTIL=y.
if(CONFIG_VITTIL)
  zephyr_library()
  zephyr_library_sources(src/vittil.c src/vittil_record.c src/vittil_net.c)
  zephyr_library_sources_ifdef(CONFIG_VITTIL_TRANSPORT_ZEPHYR src/vittil_http.c)
  zephyr_library_sources_ifdef(CONFIG_VITTIL_TRANSPORT_APP src/vittil_app.c)
  zephyr_library_sources_ifdef(CONFIG_VITTIL_REPORT_DUMP src/vittil_store.c src/vittil_dump.c)
  zephyr_library_sources_ifdef(CONFIG_VITTIL_SUMMARY src/vittil_summary.c)
  zephyr_include_directories(include)

  # nRF Connect SDK with Partition Manager on: the store's entry for it. NCS
  # reads ncs_add_partition_manager_config()'s list before it comes to a
  # module outside its own tree, so the module does that function's second
  # half itself: its file preprocessed and handed on.
  if(CONFIG_VITTIL_REPORT_DUMP AND CONFIG_PARTITION_MANAGER_ENABLED AND COMMAND preprocess_pm_yml)
    preprocess_pm_yml(${CMAKE_CURRENT_LIST_DIR}/pm.yml ${CMAKE_CURRENT_BINARY_DIR}/pm.yml)
    set_property(GLOBAL APPEND PROPERTY PM_SUBSYS_PREPROCESSED ${CMAKE_CURRENT_BINARY_DIR}/pm.yml)
  endif()

  # nRF Connect SDK's own fatal error handler is in the build: the module is
  # not the handler, so no crash summary is taken (Kconfig, VITTIL_REBOOT_ON_FATAL).
  if(CONFIG_RESET_ON_FATAL_ERROR)
    message(STATUS "vittil: CONFIG_RESET_ON_FATAL_ERROR=y, so nRF Connect SDK's handler reboots after a "
                   "crash and Vittil takes no crash summary. A stored core dump is sent as before. "
                   "Set CONFIG_RESET_ON_FATAL_ERROR=n to have the summary.")
  endif()

  # The core dump is on and the module is not its backend: the application
  # named another one (its line wins over the module's default).
  if(CONFIG_DEBUG_COREDUMP AND NOT CONFIG_VITTIL_REPORT_DUMP)
    message(WARNING "vittil: the core dump is on but Vittil is not its backend, so no dump is stored and a "
                    "crash is reported with the summary. For the dump, remove the "
                    "CONFIG_DEBUG_COREDUMP_BACKEND_...=y line from your configuration.")
  endif()

  # The module keeps the dump and there is nowhere to keep it. The build goes
  # on: the store opens nothing (vittil_store.c) and a crash is reported with
  # the summary.
  if(CONFIG_VITTIL_REPORT_DUMP AND NOT CONFIG_PARTITION_MANAGER_ENABLED)
    dt_nodelabel(vittil_partition NODELABEL "coredump_partition")
    if(NOT vittil_partition)
      message(WARNING "vittil: CONFIG_DEBUG_COREDUMP=y and the devicetree has no flash partition labelled "
                      "coredump_partition to keep the dump in, so no dump is stored and a crash is reported "
                      "with the summary. For the dump, add the partition in your board's overlay.")
    endif()
  endif()

  if(CONFIG_VITTIL_TLS_ROOTS)
    set(roots_dir ${ZEPHYR_BINARY_DIR}/include/generated/vittil)
    zephyr_library_include_directories(${roots_dir})
    foreach(root gts_root_r4 isrg_root_x2)
      generate_inc_file_for_target(${ZEPHYR_CURRENT_LIBRARY} ${CMAKE_CURRENT_LIST_DIR}/roots/${root}.der
                                   ${roots_dir}/${root}.der.inc)
    endforeach()
  endif()

  # The build's id: Zephyr links with --build-id=none; the later flag wins.
  zephyr_ld_options(${LINKERFLAGPREFIX},--build-id=sha1)
  # Its section goes after Zephyr's own, in the image's read-only memory.
  zephyr_linker_sources(SECTIONS linker/build_id.ld)

  if(CONFIG_VITTIL_ELF_UPLOAD)
    set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
      COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/tools/elf_upload.py
              ${PROJECT_BINARY_DIR}/${KERNEL_ELF_NAME}
              ${PROJECT_BINARY_DIR}/.config
              ${PROJECT_BINARY_DIR}/vittil_elf.stamp
    )
  endif()
endif()
