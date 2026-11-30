# Locate LLVM for the compiler and formatting tools.

if(NOT CENTURION_ENGINE_LLVM_ROOT)
  if(DEFINED ENV{LLVM_ROOT})
    set(_ce_llvm_root "$ENV{LLVM_ROOT}")
  else()
    find_program(_ce_brew brew)
    if(_ce_brew)
      execute_process(
        COMMAND "${_ce_brew}" --prefix llvm
        OUTPUT_VARIABLE _ce_llvm_root
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _ce_brew_result
        ERROR_QUIET)
      if(NOT _ce_brew_result EQUAL 0 OR NOT EXISTS "${_ce_llvm_root}/bin/clang++")
        unset(_ce_llvm_root)
      endif()
    endif()
    if(NOT _ce_llvm_root)
      find_program(_ce_path_clangxx clang++ REQUIRED)
      file(REAL_PATH "${_ce_path_clangxx}" _ce_path_clangxx)
      cmake_path(GET _ce_path_clangxx PARENT_PATH _ce_bin)
      cmake_path(GET _ce_bin PARENT_PATH _ce_llvm_root)
    endif()
  endif()
  set(CENTURION_ENGINE_LLVM_ROOT "${_ce_llvm_root}" CACHE PATH "Root of the LLVM installation used for the build and lint tools")
endif()
