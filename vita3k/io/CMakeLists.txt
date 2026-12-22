add_library(
	io
	STATIC
	include/io/async.h
	include/io/device.h
	include/io/filesystem.h
	include/io/functions.h
	include/io/host_names.h
	include/io/io.h
	include/io/overlay.h
	include/io/state.h
	include/io/types.h
	include/io/util.h
	include/io/vfs.h
	include/io/VitaIoDevice.h
	src/async.cpp
	src/device.cpp
	src/filesystem.cpp
	src/host_names.cpp
	src/io.cpp
	src/overlay.cpp
	src/state_functions.cpp
)

target_include_directories(io PUBLIC include)
target_link_libraries(io PUBLIC dirent mem rtc util)

if(NOT ANDROID)
	add_executable(
		io-tests
		tests/async_tests.cpp
		tests/path_tests.cpp
	)

	target_link_libraries(io-tests PRIVATE io googletest)
	add_test(NAME io COMMAND io-tests)
endif()
