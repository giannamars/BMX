#
#     Copyright (c) 2013 Battelle Memorial Institute
#     Licensed under modified BSD License. A copy of this license can be found
#     in the LICENSE file in the top level directory of this distribution.
#
target_include_directories( bmxcore
   PUBLIC
   $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}>)

if (BMX_USE_LIBSBML)
   find_package(LibSBML REQUIRED MODULE)
   target_link_libraries(bmxcore PUBLIC LibSBML::LibSBML)
   target_compile_definitions(bmxcore PUBLIC BMX_USE_LIBSBML)

   # libSBML distributions differ: some wrap the API in namespace libsbml
   # (e.g. conda-forge builds), others export the classes into the global
   # namespace. Detect which layout these headers use so bmx_fba.cpp emits
   # its using-declaration only when the namespace actually exists.
   include(CheckCXXSourceCompiles)
   set(CMAKE_REQUIRED_INCLUDES "${LibSBML_INCLUDE_DIR}")
   check_cxx_source_compiles(
      "#include <sbml/SBMLDocument.h>
       int main() { libsbml::SBMLDocument* d = nullptr; return d == nullptr ? 0 : 1; }"
      BMX_LIBSBML_HAS_NAMESPACE)
   unset(CMAKE_REQUIRED_INCLUDES)
   if (BMX_LIBSBML_HAS_NAMESPACE)
      target_compile_definitions(bmxcore PUBLIC BMX_LIBSBML_HAS_NAMESPACE)
   endif ()
endif ()

if (BMX_USE_ORTOOLS)
   if (NOT BMX_ORTOOLS_ROOT STREQUAL "")
      list(PREPEND CMAKE_PREFIX_PATH "${BMX_ORTOOLS_ROOT}")
   endif ()
   find_package(ortools CONFIG REQUIRED
      HINTS
      "${BMX_ORTOOLS_ROOT}"
      "${BMX_ORTOOLS_ROOT}/lib/cmake/ortools"
      "${BMX_ORTOOLS_ROOT}/share/ortools/cmake")
   target_link_libraries(bmxcore PUBLIC ortools::ortools)
   target_compile_definitions(bmxcore PUBLIC BMX_USE_ORTOOLS)
   target_compile_features(bmxcore PUBLIC cxx_std_20)
endif ()

target_sources( bmxcore
   PRIVATE
   bmx_chem.H
   bmx_chem_K.H
   bmx_cell_interaction.H
   bmx_cell_interaction_K.H
   bmx_chem.cpp
   bmx_fba.cpp
   bmx_cell_interaction.cpp
   )
