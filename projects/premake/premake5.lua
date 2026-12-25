workspace "wren"
  configurations { "Release", "Debug" }
  platforms { "64bit", "32bit", "64bit-no-nan-tagging" }
  defaultplatform "64bit"
  startproject "wren_test"
  location ("../" .. _ACTION)

  filter "configurations:Debug"
    targetsuffix "_d"
    defines { "DEBUG" }
    symbols "On"

  filter "configurations:Release"
    defines { "NDEBUG" }
    optimize "On"

  filter "platforms:64bit-no-nan-tagging"
    defines { "WREN_NAN_TAGGING=0" }

  --the 'xcode4' and 'gmake2' folder names
  --are simply confusing, so, simplify then
  filter { "action:xcode4" }
    location ("../xcode")

  filter "action:gmake2"
    location ("../make")

  filter { "action:gmake2", "system:bsd" }
    location ("../make.bsd")

  filter { "action:gmake2", "system:macosx" }
    location ("../make.mac")

  filter "platforms:32bit"
    architecture "x86"

  filter "platforms:64bit"
    architecture "x86_64"

  filter "system:windows"
    systemversion "latest"
    defines { "_CRT_SECURE_NO_WARNINGS" }

  filter "system:linux"
    links { "m" }

  filter "system:bsd"
    links { "m" }

project "wren"
  kind "StaticLib"
  language "C"
  cdialect "C99"
  targetdir "../../lib"

  files {
    "../../src/**.h",
    "../../src/**.c"
  }

  -- The AOT compiler is its own program (wren_aot below).
  removefiles {
    "../../src/aot/**"
  }

  includedirs {
    "../../src/include",
    "../../src/vm",
    "../../src/optional"
  }

project "wren_shared"
  kind "SharedLib"
  targetname "wren"
  language "C"
  cdialect "C99"
  targetdir "../../lib"

  files {
    "../../src/**.h",
    "../../src/**.c"
  }

  -- The AOT compiler is its own program (wren_aot below).
  removefiles {
    "../../src/aot/**"
  }

  includedirs {
    "../../src/include",
    "../../src/vm",
    "../../src/optional"
  }

project "wren_test"
  kind "ConsoleApp"
  language "C"
  cdialect "C99"
  targetdir "../../bin"
  dependson "wren"
  links { "wren" }

  files {
    "../../test/main.c",
    "../../test/test.c",
    "../../test/test.h",
    "../../test/api/*.c",
    "../../test/api/*.h"
  }

  -- src/vm is for the debugger API test, which inspects VM internals.
  includedirs {
    "../../src/include",
    "../../src/vm"
  }

-- The ahead-of-time compiler (see doc/aot/DESIGN.md).
project "wren_aot"
  kind "ConsoleApp"
  language "C"
  cdialect "C99"
  targetdir "../../bin"
  dependson "wren"
  links { "wren" }

  files {
    "../../src/aot/*.c",
    "../../src/aot/*.h"
  }

  includedirs {
    "../../src/include",
    "../../src/vm",
    "../../src/aot"
  }

-- The test runner with native code for every test module. Before building it
-- runs wren_aot over test/ into build/aot_test. Run the suite with:
--   python util/test.py --suffix=_aot
project "wren_test_aot"
  kind "ConsoleApp"
  language "C"
  cdialect "C99"
  targetdir "../../bin"
  targetname "wren_test_aot"
  dependson { "wren", "wren_aot" }
  links { "wren" }
  defines { "WREN_AOT_TEST" }

  filter "configurations:Debug"
    targetsuffix "_d"
  filter {}

  files {
    "../../test/main.c",
    "../../test/test.c",
    "../../test/test.h",
    "../../test/api/*.c",
    "../../test/api/*.h",
    "../../build/aot_test/aot_tests.c",
    "../../build/aot_test/aot_tests_0.c",
    "../../build/aot_test/aot_tests_1.c",
    "../../build/aot_test/aot_tests_2.c",
    "../../build/aot_test/aot_tests_3.c",
    "../../build/aot_test/aot_tests_4.c",
    "../../build/aot_test/aot_tests_5.c",
    "../../build/aot_test/aot_tests_6.c",
    "../../build/aot_test/aot_tests_7.c"
  }

  includedirs {
    "../../src/include",
    "../../src/vm"
  }

  -- make has no rule for the generated files: they come from prebuild.
  makesettings {
    ".DEFAULT_GOAL := all",
    "$(addprefix ../../build/aot_test/,aot_tests.c $(foreach n,0 1 2 3 4 5 6 7,aot_tests_$(n).c)): prebuild",
    "\t@:"
  }

  prebuildcommands {
    "{MKDIR} \"%{wks.location}/../../build/aot_test\"",
    "\"%{wks.location}/../../bin/wren_aot%{cfg.buildcfg == 'Debug' and '_d' or ''}\" --split 8 --table wrenAotTestModules -o \"%{wks.location}/../../build/aot_test/aot_tests\" --dir \"%{wks.location}/../../test\""
  }

-- The test runner with the test suite compiled by the x64 backend: machine
-- code in build/aot_x64/aot_tests.obj (Windows, COFF) or aot_tests.o (Linux,
-- ELF), glue in aot_tests.c. x64 only, and the code assumes NaN tagging.
--   python util/test.py --suffix=_aot_x64
local aotObject = os.target() == "windows" and "aot_tests.obj" or "aot_tests.o"
if os.target() == "windows" or os.target() == "linux" then
project "wren_test_aot_x64"
  kind "ConsoleApp"
  language "C"
  cdialect "C99"
  targetdir "../../bin"
  targetname "wren_test_aot_x64"
  removeplatforms { "32bit", "64bit-no-nan-tagging" }
  dependson { "wren", "wren_aot" }
  links { "wren" }
  defines { "WREN_AOT_TEST" }

  filter "configurations:Debug"
    targetsuffix "_d"
  filter {}

  files {
    "../../test/main.c",
    "../../test/test.c",
    "../../test/test.h",
    "../../test/api/*.c",
    "../../test/api/*.h",
    "../../build/aot_x64/aot_tests.c"
  }

  includedirs {
    "../../src/include",
    "../../src/vm"
  }

  linkoptions { "\"%{wks.location}/../../build/aot_x64/" .. aotObject .. "\"" }

  -- make has no rule for the generated files: they come from prebuild. The
  -- object is a link dependency so a new one relinks.
  makesettings {
    ".DEFAULT_GOAL := all",
    "LDDEPS += ../../build/aot_x64/" .. aotObject,
    "../../build/aot_x64/aot_tests.c ../../build/aot_x64/" .. aotObject .. ": prebuild",
    "\t@:"
  }

  prebuildcommands {
    "{MKDIR} \"%{wks.location}/../../build/aot_x64\"",
    "\"%{wks.location}/../../bin/wren_aot%{cfg.buildcfg == 'Debug' and '_d' or ''}\" --backend x64 --table wrenAotTestModules -o \"%{wks.location}/../../build/aot_x64/aot_tests\" --dir \"%{wks.location}/../../test\""
  }
end
