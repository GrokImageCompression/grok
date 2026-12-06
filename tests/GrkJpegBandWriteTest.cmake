# Copyright (C) 2016-2026 Grok Image Compression Inc.
#
# This source code is free software: you can redistribute it and/or modify
# it under the terms of the GNU Affero General Public License, version 3,
# as published by the Free Software Foundation.
#
# This source code is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU Affero General Public License for more details.
#
# You should have received a copy of the GNU Affero General Public License
# along with this program. If not, see <http://www.gnu.org/licenses/>.

file(MAKE_DIRECTORY "${WORK_DIR}")
set(ppm "${WORK_DIR}/input.ppm")
# Distinct rows expose repeated or reordered data. The height leaves a short final band.
set(pixels "P3\n67 73\n255\n")
foreach(y RANGE 0 72)
  math(EXPR green "${y} * 3")
  math(EXPR blue "255 - ${y}")
  string(REPEAT "${y} ${green} ${blue} " 67 row)
  string(APPEND pixels "${row}\n")
endforeach()
file(WRITE "${ppm}" "${pixels}")

foreach(layout IN ITEMS single tiled)
  set(tile_args)
  if(layout STREQUAL "tiled")
    set(tile_args -t 37,35)
  endif()
  set(j2k "${WORK_DIR}/${layout}.j2k")
  execute_process(COMMAND "${COMPRESS}" -H 2 -i "${ppm}" -o "${j2k}" -n 4 ${tile_args}
                  COMMAND_ERROR_IS_FATAL ANY)
  foreach(reduce IN ITEMS 0 1)
    set(whole "${WORK_DIR}/${layout}-r${reduce}-whole.jpg")
    # An explicit full-image region uses the whole-image writer.
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env GRK_MERCURY=0
                    "${DECOMPRESS}" -H 2 -i "${j2k}" -o "${whole}" -r ${reduce} -d 0,0,67,73
                    COMMAND_ERROR_IS_FATAL ANY)
    foreach(mercury IN ITEMS 0 1)
      set(band "${WORK_DIR}/${layout}-r${reduce}-mercury${mercury}.jpg")
      execute_process(COMMAND "${CMAKE_COMMAND}" -E env GRK_MERCURY=${mercury}
                      "${DECOMPRESS}" -H 2 -i "${j2k}" -o "${band}" -r ${reduce}
                      COMMAND_ERROR_IS_FATAL ANY)
      execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${band}" "${whole}"
                      RESULT_VARIABLE differs)
      if(differs)
        message(FATAL_ERROR "${band} differs from ${whole}")
      endif()
    endforeach()
  endforeach()
endforeach()
