-- The architecture of the machine-code AOT test runner (wren_test_aot_x64 or
-- wren_test_aot_a64, below). premake can't tell the host's architecture, so
-- the checked-in projects are for x86-64; on an AArch64 Linux machine,
-- regenerate with --aot-arch=a64 (which also builds the 64bit platform for
-- ARM64).
newoption {
  trigger = "aot-arch",
  value = "ARCH",
  description = "Machine-code AOT test runner to generate",
  default = "x64",
  allowed = { { "x64", "x86-64" }, { "a64", "AArch64 (Linux)" } }
}

local aotArch = _OPTIONS["aot-arch"] or "x64"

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
    architecture(aotArch == "a64" and "ARM64" or "x86_64")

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

-- The test runner with the test suite compiled to machine code: the x64
-- backend by default (build/aot_x64/aot_tests.obj on Windows, COFF, or
-- aot_tests.o on Linux, ELF), or with --aot-arch=a64 the AArch64 backend
-- (build/aot_a64/aot_tests.o, Linux only). The glue is in aot_tests.c. The
-- machine code assumes NaN tagging.
--   python util/test.py --suffix=_aot_x64   (or _aot_a64)
-- To test the AArch64 code on an x64 machine, see util/aot_cross_a64.sh.
local aotDir = "aot_" .. aotArch
local aotObject = os.target() == "windows" and "aot_tests.obj" or "aot_tests.o"
local aotBackend = aotArch == "a64" and "a64" or "x64"
if (aotArch == "x64" and (os.target() == "windows" or os.target() == "linux")) or
   (aotArch == "a64" and os.target() == "linux") then
project("wren_test_aot_" .. aotArch)
  kind "ConsoleApp"
  language "C"
  cdialect "C99"
  targetdir "../../bin"
  targetname("wren_test_aot_" .. aotArch)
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
    "../../build/" .. aotDir .. "/aot_tests.c"
  }

  includedirs {
    "../../src/include",
    "../../src/vm"
  }

  linkoptions { "\"%{wks.location}/../../build/" .. aotDir .. "/" .. aotObject .. "\"" }

  -- make has no rule for the generated files: they come from prebuild. The
  -- object is a link dependency so a new one relinks.
  makesettings {
    ".DEFAULT_GOAL := all",
    "LDDEPS += ../../build/" .. aotDir .. "/" .. aotObject,
    "../../build/" .. aotDir .. "/aot_tests.c ../../build/" .. aotDir .. "/" .. aotObject .. ": prebuild",
    "\t@:"
  }

  prebuildcommands {
    "{MKDIR} \"%{wks.location}/../../build/" .. aotDir .. "\"",
    "\"%{wks.location}/../../bin/wren_aot%{cfg.buildcfg == 'Debug' and '_d' or ''}\" --backend " .. aotBackend .. " --table wrenAotTestModules -o \"%{wks.location}/../../build/" .. aotDir .. "/aot_tests\" --dir \"%{wks.location}/../../test\""
  }
end
