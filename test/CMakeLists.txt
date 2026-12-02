project(tests)
cmake_minimum_required(VERSION 3.18)

include_directories(${util_SOURCE_DIR})
include_directories(${libporto_SOURCE_DIR})
include_directories(${src_SOURCE_DIR})
include_directories(${src_BINARY_DIR})
include_directories(${porto_SOURCE_DIR})
include_directories(${porto_BINARY_DIR})
include_directories(${PROTOBUF_INCLUDE_DIRS})

add_executable(portotest portotest.cpp test.cpp selftest.cpp stresstest.cpp)
target_link_libraries(portotest nlohmann-safe version porto portocore util config pthread rt fmt rpc_proto ${PROTOBUF_STATIC_LIBRARY} ${LIBNL} ${LIBNL_ROUTE})
set_target_properties(portotest PROPERTIES LINK_FLAGS "-pthread")

add_executable(mem_touch mem_touch.c)

add_executable(fuse-helper fuse-helper.cpp)
target_link_libraries(fuse-helper pthread)

add_executable(hijack hijack.cpp)
target_link_libraries(hijack porto pthread fmt rpc_proto ${PROTOBUF_STATIC_LIBRARY})

macro(ADD_PYTHON_TEST NAME)
         add_test(NAME ${NAME}
                  COMMAND sudo PYTHONPATH=${CMAKE_SOURCE_DIR}/src/api/python python3 -uB ${CMAKE_SOURCE_DIR}/test/test-${NAME}.py
                  WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
endmacro()

# head

# interface tests

add_executable(portorun-test portorun.cpp)
target_link_libraries(portorun-test portocore)
add_dependencies(portorun-test portod portoinit)
add_test(NAME portorun COMMAND sudo $<TARGET_FILE:portorun-test>
         WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
set_tests_properties(portorun PROPERTIES SKIP_RETURN_CODE 77)
ADD_PYTHON_TEST(api)
ADD_PYTHON_TEST(wait)
ADD_PYTHON_TEST(spec)
ADD_PYTHON_TEST(userns)
ADD_PYTHON_TEST(enable-fuse)
ADD_PYTHON_TEST(fuse-network)

if(EXISTS /usr/bin/go AND EXISTS /usr/share/gocode/src/github.com/golang/protobuf)
add_test(NAME go_api
         COMMAND sudo go test -v api/go/porto
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
set_tests_properties(go_api
                     PROPERTIES
                     ENVIRONMENT GOPATH=${CMAKE_SOURCE_DIR}:/usr/share/gocode)
endif()

ADD_PYTHON_TEST(ct-state)
ADD_PYTHON_TEST(knobs)
ADD_PYTHON_TEST(std-streams)
ADD_PYTHON_TEST(labels)
ADD_PYTHON_TEST(ulimit)
ADD_PYTHON_TEST(place)
ADD_PYTHON_TEST(mount)
ADD_PYTHON_TEST(aufs)
ADD_PYTHON_TEST(vcheck)
ADD_PYTHON_TEST(symlink)
ADD_PYTHON_TEST(devices)
ADD_PYTHON_TEST(nest-devices)
ADD_PYTHON_TEST(systemd)
ADD_PYTHON_TEST(os)
ADD_PYTHON_TEST(cgroupns)
ADD_PYTHON_TEST(cgroupfs-hierarchy)
ADD_PYTHON_TEST(import-layer-cgroup)
ADD_PYTHON_TEST(layer-lz4)
ADD_PYTHON_TEST(unsupported-properties)
ADD_PYTHON_TEST(extra_properties)
ADD_PYTHON_TEST(jobs)
ADD_PYTHON_TEST(docker-images)
ADD_PYTHON_TEST(storage)

ADD_PYTHON_TEST(portoctl-exec)
ADD_PYTHON_TEST(portoctl-wait)
ADD_PYTHON_TEST(self-container)
ADD_PYTHON_TEST(portoctl-attach)
#ADD_PYTHON_TEST(portoctl-bind)
ADD_PYTHON_TEST(sched-idle)
ADD_PYTHON_TEST(freezer)

# limits test

# ADD_PYTHON_TEST(io-stat)

ADD_PYTHON_TEST(mem-overcommit)
ADD_PYTHON_TEST(mem_limit_total)
ADD_PYTHON_TEST(mem-recharge)
ADD_PYTHON_TEST(dirty-limit)
ADD_PYTHON_TEST(cpu_limit)
ADD_PYTHON_TEST(cpu-jail)
ADD_PYTHON_TEST(cpu_policy)
ADD_PYTHON_TEST(io-limit)

# functional tests

ADD_PYTHON_TEST(uid_handling)
ADD_PYTHON_TEST(unpriv-cred)
ADD_PYTHON_TEST(isolation)
ADD_PYTHON_TEST(security)
ADD_PYTHON_TEST(hijack)
ADD_PYTHON_TEST(net)
ADD_PYTHON_TEST(net-autoconf-wait)
ADD_PYTHON_TEST(net-namespace)
ADD_PYTHON_TEST(net-sched)
ADD_PYTHON_TEST(net-limit-soft)
ADD_PYTHON_TEST(tc-classes)
ADD_PYTHON_TEST(tc-rebuild)
ADD_PYTHON_TEST(locate-process)
# ADD_PYTHON_TEST(prev_release_upgrade)
ADD_PYTHON_TEST(oom)
ADD_PYTHON_TEST(hugetlb)
ADD_PYTHON_TEST(coredump)
ADD_PYTHON_TEST(net-ifup)
ADD_PYTHON_TEST(net-props)
ADD_PYTHON_TEST(net-xvlan)
ADD_PYTHON_TEST(net-ipoib)
# race detection, run manually
# ADD_PYTHON_TEST(net-autoconf)

ADD_PYTHON_TEST(volume-restore)
ADD_PYTHON_TEST(volume-idmap)
ADD_PYTHON_TEST(htb-restore)
ADD_PYTHON_TEST(retriability)
ADD_PYTHON_TEST(async-cleanup)
ADD_PYTHON_TEST(clear)

ADD_PYTHON_TEST(volume_list)
# TODO(ovov): enable this
# ADD_PYTHON_TEST(volume-nbd)

# legacy tests

add_test(NAME portotest
         COMMAND sudo ${CMAKE_BINARY_DIR}/portotest --except recovery wait_recovery volume_recovery leaks
         WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

ADD_PYTHON_TEST(legacy-root-loop)

# slow tests

ADD_PYTHON_TEST(mem_limit)
ADD_PYTHON_TEST(volume_backends)
ADD_PYTHON_TEST(volume_overlap)
ADD_PYTHON_TEST(volume_places)
ADD_PYTHON_TEST(volume_links)
ADD_PYTHON_TEST(volume_queue)
# ADD_PYTHON_TEST(volume_sync)
ADD_PYTHON_TEST(portod_cli)
ADD_PYTHON_TEST(recovery)
ADD_PYTHON_TEST(volume-create-race)
ADD_PYTHON_TEST(volume-remove-race)
ADD_PYTHON_TEST(volume-spec)

add_test(NAME leaks
         COMMAND sudo ${CMAKE_BINARY_DIR}/portotest leaks
         WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

ADD_PYTHON_TEST(performance)

# add_test(NAME fuzzer_soft
#          COMMAND sudo -E PYTHONPATH=${CMAKE_SOURCE_DIR}/src/api/python python -uB ${CMAKE_SOURCE_DIR}/test/fuzzer.py --no-kill
#          WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# add_test(NAME fuzzer
#          COMMAND sudo -E PYTHONPATH=${CMAKE_SOURCE_DIR}/src/api/python python -uB ${CMAKE_SOURCE_DIR}/test/fuzzer.py
#          WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# set_tests_properties(fuzzer
#                      PROPERTIES
#                      ENVIRONMENT "USE_PORTO_KERNEL=${USE_PORTO_KERNEL}")

# set_tests_properties(fuzzer_soft
#                      PROPERTIES
#                      ENVIRONMENT "USE_PORTO_KERNEL=${USE_PORTO_KERNEL}")
# tail

ADD_PYTHON_TEST(stats)

# end
