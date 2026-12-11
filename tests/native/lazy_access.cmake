# Lazy resolve against real CPU accesses: four threads read the published image
# through aliased views after a partial CPU write while another thread reads
# resolve targets; every frame and the final targets must match immediate
# publication, and the lazy run must deliver through read-watch faults.
#   -DPROBE=... -DOUTPUT=... -DAPI=d3d12|vulkan
file(REMOVE_RECURSE "${OUTPUT}")
get_filename_component(probe_directory "${PROBE}" DIRECTORY)
foreach(lazy false true)
  execute_process(COMMAND "${PROBE}" "${OUTPUT}/${lazy}" "${API}" 12 --draws 64 --resolves 4
      --lazy-access native_lazy_resolve=${lazy} native_stats=true
      WORKING_DIRECTORY "${probe_directory}" TIMEOUT 120
      RESULT_VARIABLE result OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT result EQUAL 0 OR NOT out MATCHES "PASS frames=12")
    message(FATAL_ERROR "native_lazy_resolve=${lazy}: ${result}\n${out}${err}")
  endif()
  string(REGEX MATCHALL "(frame [0-9]+ scanout|targets) [0-9a-f]+" hashes_${lazy} "${out}")
endforeach()
list(LENGTH hashes_true count)
if(NOT count EQUAL 13 OR NOT hashes_false STREQUAL hashes_true)
  message(FATAL_ERROR "lazy resolve changed CPU-visible results:\n${hashes_false}\n${hashes_true}")
endif()
string(REGEX MATCH "lazy resolve pending_batches=[0-9]+ pending_mb=[0-9]+ dropped_writes=[0-9]+ deliveries=([0-9]+)" stats "${out}")
if(NOT CMAKE_MATCH_1 GREATER 0)
  message(FATAL_ERROR "no lazy delivery happened: ${stats}")
endif()
message("12 frames and resolve targets match immediate publication; ${stats}")
