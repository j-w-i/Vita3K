set(SOURCE_LIST
	include/kernel/state.h
	include/kernel/types.h
	include/kernel/thread/thread_state.h
	include/kernel/thread/scheduler.h
	include/kernel/thread/wait.h
	include/kernel/sync_primitives.h
	include/kernel/relocation.h
	include/kernel/kernel_object.h
	include/kernel/object_limits.h
	include/kernel/object_store.h
	include/kernel/msgpipe_requests.h
	include/kernel/debugger.h
	include/kernel/load_self.h
	include/kernel/callback.h
	include/kernel/memory.h
	include/kernel/multiple_events.h
	include/kernel/vm_exception.h
	src/kernel.cpp
	src/scheduler.cpp
	src/thread.cpp
	src/debugger.cpp
	src/load_self.cpp
	src/sync_primitives.cpp
	src/msgpipe_requests.cpp
	src/relocation.cpp
	src/callback.cpp
	src/memory.cpp
	src/multiple_events.cpp
	src/vm_exception.cpp
)

add_library(
	kernel
	STATIC
	${SOURCE_LIST}
)

target_include_directories(kernel PUBLIC include ${CMAKE_CURRENT_SOURCE_DIR}/../emuenv/include)
target_link_libraries(kernel PUBLIC rtc cpu mem util nids)
target_link_libraries(kernel PRIVATE miniz vita-toolchain)
if(TRACY_ENABLE_ON_CORE_COMPONENTS)
	target_link_libraries(kernel PRIVATE tracy)
endif()
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SOURCE_LIST})

if(NOT ANDROID)
	add_executable(
		kernel-tests
		tests/msgpipe_requests_tests.cpp
		tests/object_limits_tests.cpp
		tests/scheduler_tests.cpp
		tests/thread_pause_tests.cpp
	)

	target_link_libraries(kernel-tests PRIVATE kernel googletest)
	add_test(NAME kernel COMMAND kernel-tests)
endif()
