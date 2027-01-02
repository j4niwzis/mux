cmake_minimum_required(VERSION 4.3.4 FATAL_ERROR)

# mux: one chat client for XMPP and Matrix, as C++26 modules.
#
#   mux.net     all I/O, on one io_context, run by fibers: TCP, TLS, DNS
#   mux.core    the model every protocol fills: accounts, conversations,
#               messages, presence -- and the changes to it
#   mux.proto.xmpp.client    an XMPP account, through tern
#   mux.http    HTTPS requests from a fiber, with Beast
#   mux.proto.matrix.client  a Matrix account, through loom
#   mux-cli     the network half on a terminal, until the window is there
#
# Every dependency comes through cmake-everywhere: the machine's copy where
# it has one with what is needed, and a pinned source where it has not.
include(${CMAKE_CURRENT_LIST_DIR}/cmake/import-std.cmake)
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT COMMAND cme_declare_port AND NOT CMAKE_PROJECT_TOP_LEVEL_INCLUDES)
  set(CMAKE_PROJECT_TOP_LEVEL_INCLUDES ${CMAKE_CURRENT_LIST_DIR}/cmake/get_cme.cmake)
endif()

project(mux VERSION 0.1 LANGUAGES C CXX)

# With libstdc++, clang 23.1.4 at least: before it, clang with libstdc++'s
# std module found no operator| for a range adaptor closure another imported
# module had made first, and every pipe had to be written in the call form
# (CODE_STYLE.md). libc++ never had the trouble.
include(CheckCXXSymbolExists)
check_cxx_symbol_exists(__GLIBCXX__ "version" mux_libstdcxx)
if(mux_libstdcxx AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 23.1.4)
  message(FATAL_ERROR "mux with libstdc++ needs clang 23.1.4 or later; this is ${CMAKE_CXX_COMPILER_VERSION}")
endif()

# Keep direct requests distinct from requests made by the libraries themselves.
macro(mux_find_package mux_requested_package)
  set_property(GLOBAL APPEND PROPERTY MUX_ABOUT_PRIMARY_PACKAGES "${mux_requested_package}")
  cme_find_package(${mux_requested_package} ${ARGN})
endmacro()

# Native objects throughout the build: no link-time optimisation.
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION OFF)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)

if(NOT COMMAND cme_provider)
  message(FATAL_ERROR
    "cmake-everywhere is not installed in this build, so nothing answers "
    "find_package. CMAKE_PROJECT_TOP_LEVEL_INCLUDES is only read by the "
    "top-level project() call: configure this directory, and not a "
    "subdirectory of it.")
endif()

set(mux_desktop_default ON)
if(ANDROID)
  set(mux_desktop_default OFF)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  include(cmake/android.cmake)
endif()
include(CMakeDependentOption)
cmake_dependent_option(MUX_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL} "NOT ANDROID" OFF)
option(MUX_CLI "Build the terminal client" ${mux_desktop_default})
# The window: SDL3 and skiff, with Skia on GL.
option(MUX_UI "Build the window, and the mux program" ON)

# clang's -fconstexpr-steps: one value for mux and every library of the
# family under it. Each of them adds its own to what imports it, and CMake
# builds a module again for every set of flags it is imported with -- and
# the std module once for each of those. alef, chevron and tern said 1e8 and
# knot and loom 3e8, so a target importing both kinds had a set of flags
# none of them was built with, every module of theirs was built a second
# time, and the collation found std two ways ("Disagreement of the location
# of the 'std' module"). One value, set before any of them is read, and
# there is one set of flags.
# Without RTTI, where asked: nothing of mux's family uses typeid -- skiff
# names its nodes without it (scene::NodeKind) -- and what the type names
# took in the binary goes. The flag decides what a module's interface is,
# so it is the whole build's, given once, here: std, Boost, every library
# under mux and mux itself compiled alike (Boost sees it and says
# BOOST_NO_RTTI itself). Off by default until every library built here has
# been built without it.
option(MUX_NO_RTTI "Build everything without RTTI (-fno-rtti)" OFF)
if(MUX_NO_RTTI AND NOT MSVC)
  string(APPEND CMAKE_CXX_FLAGS " -fno-rtti")
elseif(MUX_NO_RTTI)
  string(APPEND CMAKE_CXX_FLAGS " /GR-")
endif()

# Full BMIs outside a release build. There a view is not inline
# (MUX_INLINE_IN_RELEASE), and a reduced BMI leaves out the definition of a
# function that is not inline -- also one whose deduced type is a class
# local to it, as every view's is (SKIFF_NAMED): clang 23 then recursed
# without end looking up names over that class in a unit importing it
# through another module (scene.cc, window_host.cc; reproduced and reported:
# shared mux/clang-crash). A full BMI keeps the definitions.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options($<$<AND:$<COMPILE_LANGUAGE:CXX>,$<NOT:$<CONFIG:Release>>>:-fno-modules-reduced-bmi>)
endif()

set(MUX_CONSTEXPR_STEPS 300000000 CACHE STRING
  "clang's -fconstexpr-steps for mux and the family of libraries under it")
foreach(family IN ITEMS ALEF CHEVRON TERN KNOT LOOM SPLICE)
  set(${family}_CONSTEXPR_STEPS ${MUX_CONSTEXPR_STEPS} CACHE STRING
    "clang's -fconstexpr-steps, as mux sets it for the whole family")
endforeach()

# The flags that decide which copy of std a target is compiled against are
# given as the libraries of the family give them: to what imports the
# library, not to the whole build. The std target itself is built without
# them, so everything that imports a module -- mux, its tests, googletest --
# is compiled against a std synthesized for its flags, one for all of them.
# Given to the whole build, the std target had them too, and a test that had
# no other difference was handed that one while googletest's interfaces
# named the synthesized one. The step count is the same number for all of
# the family (below), and alef's constant interpreter flag is on mux's
# modules as it is on alef's.

# The libraries of this family, each pinned to a commit.
# chevron, which tern reads the XML of streams with: mux reads a message's
# HTML with it too (dialect::html). Declared first so tern and Mux use
# the same streaming reader, including iterative ignored-markup parsing.
cme_declare_port(NAME chevron PROVIDES chevron
  GITHUB_REPOSITORY j4niwzis/chevron
  GIT_TAG e0bf8985c23d0de5d20d1581244210ddac602c86
  # What the pin is: a copy installed on the machine from before it (0.1,
  # before spl::remapped and chevron.escape) is passed over.
  VERSION 0.2
  LICENSE AGPL-3.0-only
  TARGETS chevron)
cme_options(chevron "CHEVRON_TESTS OFF")
cme_declare_port(NAME tern PROVIDES tern
  GITHUB_REPOSITORY j4niwzis/tern
  GIT_TAG 93ea4ac61084b22f0456ddfde5c57d73eccb7c4b
  LICENSE AGPL-3.0-only
  TARGETS tern)
cme_options(tern "TERN_TESTS OFF" "TERN_EXAMPLES OFF")
# cairn: IRC -- lines, messages, the client's registration and SASL --
# sans-IO, which the IRC protocol's account runs on mux.net's stream.
cme_declare_port(NAME cairn PROVIDES cairn
  GITHUB_REPOSITORY j4niwzis/cairn
  GIT_TAG 3bbd27d5f24b485b436910f7a4a9b86ddb94f857
  LICENSE AGPL-3.0-only
  TARGETS cairn)
cme_options(cairn "CAIRN_TESTS OFF" "CAIRN_BENCHMARKS OFF")
cme_declare_port(NAME loom PROVIDES loom
  GITHUB_REPOSITORY j4niwzis/loom
  GIT_TAG 4965324c9815837b8fe5ff3c4176e0a0e7c6946a
  VERSION 0.1.1
  LICENSE AGPL-3.0-only
  TARGETS loom)
cme_options(loom "LOOM_TESTS OFF")

# Boost: Asio for the sockets and the loop, Beast for Matrix's HTTP,
# Context for the fibers, and PFR as a module for what reads with it.
set(mux_context context)
set(mux_fibers src/fibers.cc)
set(mux_http_connection src/http_connection.cc)
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  set(mux_context)
  set(mux_fibers src/fibers_web.cc)
  set(mux_http_connection src/http_connection_web.cc)
endif()
mux_find_package(Boost COMPONENTS asio_core beast pfr[modules] ${mux_context} REQUIRED)
mux_find_package(OpenSSL REQUIRED)

# Boost's definitions reach what links Boost, and nothing else, as in the
# libraries under mux: defined for the whole build they were on the std
# target too, and mux's modules were matched to it rather than to the std
# the family's modules were built against.

# splice, declared and found before alef: alef declares its own pin of it,
# and the first declaration is the one built -- found after alef, mux's pin
# (with spl::remapped) was passed over for alef's.
# splice: what the family shares -- spl::variant (a variant built in time
# linear in its alternatives; outside a release build, reached through
# tables) and spl::overloaded. Its tables as mux's handlers are: erased
# outside a release build where MUX_ERASE_HANDLERS says so.
set(SPLICE_ERASE ${MUX_ERASE_HANDLERS} CACHE BOOL "spl::variant through tables outside a release build, as mux's handlers")
cme_declare_port(NAME splice PROVIDES splice
  GITHUB_REPOSITORY j4niwzis/splice
  GIT_TAG 477464d7aa200fec2aebce5daed40a6dbcbb07b1
  # Failed variant/callable replacement must not retain a destroyed object.
  VERSION 0.4.3
  LICENSE GPL-3.0-only
  TARGETS splice)
cme_options(splice "SPLICE_TESTS OFF")
mux_find_package(splice 0.4.3 REQUIRED)

# alef, which tern reads addresses with and skiff lays text out with, asked
# for once with all that both of them need, before either asks: a later ask
# for more of it finds it already built without that, and stops.
cme_declare_port(NAME alef PROVIDES alef
  GITHUB_REPOSITORY j4niwzis/alef
  GIT_TAG fffad9b65df34a79a38acea67555e6e6c5ce30a9
  # Alef's pipe overloads remain reachable across Clang/libstdc++ imports.
  VERSION 0.1.1
  LICENSE AGPL-3.0-only
  TARGETS alef)
cme_options(alef "ALEF_TESTS OFF")
mux_find_package(alef 0.1.1 COMPONENTS precis idna grapheme line bidi emoji REQUIRED)


# knot, with concrete writer frames and streaming raw JSON: what is not
# typed is kept as JSON text, no tree. The project's pin is also used by
# loom.
cme_declare_port(NAME knot PROVIDES knot
  GITHUB_REPOSITORY j4niwzis/knot
  GIT_TAG b40e838e9b39a1c49740f0bf49d0c942e27bf78f
  LICENSE AGPL-3.0-only)

# Found by itself, and linked by itself: mux imports it (a message's HTML),
# not only tern.
# knot is linked directly by mux_vault and mux_config, but its package
# is already resolved through chevron/tern.
set_property(GLOBAL APPEND PROPERTY MUX_ABOUT_PRIMARY_PACKAGES knot)
mux_find_package(chevron 0.2 REQUIRED)
mux_find_package(tern REQUIRED)
mux_find_package(cairn REQUIRED)

# One library of mux's modules, as the libraries it stands on have: modules
# are what separates them. The window's two join it where the window is
# built.
# The protocols turned on, each from its own folder (cmake/protocols.cmake).
include(cmake/protocols.cmake)
# The plugins turned on, each from its own folder (cmake/plugins.cmake).
include(cmake/plugins.cmake)
# Of loom, only what the protocols and plugins turned on ask for (their
# LOOM): a build without encryption, calls or push compiles none of their
# parts. None where Matrix is off. vodozemac -- the kazv project's C++
# bindings of the Rust library, built by cargo through cmake-everywhere --
# only where loom.crypto is asked for (end-to-end encryption).
get_property(mux_loom_components GLOBAL PROPERTY MUX_LOOM_COMPONENTS)
list(REMOVE_DUPLICATES mux_loom_components)
set(mux_loom_libraries)
if(mux_loom_components)
  mux_find_package(loom 0.1.1 COMPONENTS ${mux_loom_components} REQUIRED)
  list(APPEND mux_loom_libraries loom)
  if("crypto" IN_LIST mux_loom_components)
    mux_find_package(vodozemac REQUIRED)
    list(APPEND mux_loom_libraries vodozemac::vodozemac)
    # loom.crypto includes the bridge's headers (rust/cxx.h) cargo makes:
    # loom built -- its sources scanned too -- only once they are there.
    # Without it a fast build scanned wire.cc first and found no header.
    if(TARGET loom AND TARGET vodozemac-rust)
      add_dependencies(loom vodozemac-rust)
    endif()
  endif()
endif()
add_library(mux_modules)
target_sources(mux_modules PUBLIC FILE_SET CXX_MODULES BASE_DIRS src ${mux_generated}
  FILES ${mux_protocol_core} ${mux_enabled_core} ${mux_plugin_types} ${mux_plugins_types}
        ${mux_plugin_model} ${mux_plugins_model} ${mux_plugin_changes} ${mux_plugins_changes} src/core_ids.cc src/levels.cc src/proto/changes.cc src/proto/proto.cc src/proto/protocols.cc
        src/core.cc ${mux_fibers} src/net.cc src/http_types.cc ${mux_http_connection} src/http.cc src/preview.cc src/media.cc src/proto/clients.cc
        src/logic/text.cc src/logic/search.cc src/logic/reading.cc src/logic/drafts.cc src/logic/notifications.cc
        src/logic/link_base.cc src/proto/links.cc
        src/logic/forwarding.cc src/logic/links.cc src/logic/sending.cc src/logic/messages.cc
        src/logic/blurhash.cc src/logic/emoji.cc src/logic/reactions.cc src/logic/formatting.cc src/logic/room_events.cc
        ${mux_plugin_matrix} ${mux_plugins_matrix} ${mux_plugin_xmpp} ${mux_plugins_xmpp} ${mux_plugin_irc} ${mux_plugins_irc})
target_compile_features(mux_modules PUBLIC cxx_std_26)
# The emoji's keywords, as Unicode's CLDR annotates them in English and in
# Russian -- what the emoji search matches besides the names, as Telegram's
# does ("100" finds the hundred points): fetched once at a pinned commit and
# checked, and put in the binary by emoji_keywords.cc's #embed.
set(mux_cldr_dir ${CMAKE_BINARY_DIR}/cldr)
foreach(pair "en;514bc93ac647211d0f422f63978d1eeec6aa759d0cd8c3e8c5da6cf5a536784b"
             "ru;e8b2257e3139029b1c04dd15dcc50b818bf1830687cfd6fd40f0b5ad336aaa83")
  list(GET pair 0 language)
  list(GET pair 1 hash)
  if(NOT EXISTS ${mux_cldr_dir}/${language}.xml)
    file(DOWNLOAD
      https://raw.githubusercontent.com/unicode-org/cldr/90e46ed15ee4716196d3299f669eff6259ec1dca/common/annotations/${language}.xml
      ${mux_cldr_dir}/${language}.xml
      EXPECTED_HASH SHA256=${hash}
      TLS_VERIFY ON)
  endif()
endforeach()
target_sources(mux_modules PRIVATE src/emoji_keywords.cc)
# The models, each made once (extern elsewhere).
target_sources(mux_modules PRIVATE src/model_chats.cc src/ui/model_shown.cc src/ui/about_build.cc)
# The bubble and the side column made in units of their own, held: only
# where skiff erases what its combinators return (outside a release build,
# SKIFF_ERASE_WALKS on, SKIFF_CONCRETE_COMBINATORS off). In a release build
# they are made where they are put, typed (bubble_of, side_column_of), and
# these units -- which build their pieces under the table's rules -- did not
# compile.
set(mux_erase_walks ON)  # skiff's default, where its option is not said yet
if(DEFINED SKIFF_ERASE_WALKS)
  set(mux_erase_walks ${SKIFF_ERASE_WALKS})
endif()
target_sources(mux_modules PRIVATE
  "$<$<AND:$<BOOL:${mux_erase_walks}>,$<NOT:$<CONFIG:Release>>,$<NOT:$<BOOL:${SKIFF_CONCRETE_COMBINATORS}>>>:${CMAKE_CURRENT_SOURCE_DIR}/src/ui/message_body.cc;${CMAKE_CURRENT_SOURCE_DIR}/src/ui/conversations_side_made.cc>")
set_property(SOURCE src/emoji_keywords.cc APPEND PROPERTY COMPILE_OPTIONS --embed-dir=${mux_cldr_dir})
set_property(SOURCE src/emoji_keywords.cc APPEND PROPERTY OBJECT_DEPENDS "${mux_cldr_dir}/en.xml;${mux_cldr_dir}/ru.xml")
# The flags that decide which std module a target gets: the same on every
# library of modules in the build, or two std modules meet in one importer.
set(mux_std_flags
  $<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:-fconstexpr-steps=${MUX_CONSTEXPR_STEPS}>
  $<$<AND:$<COMPILE_LANG_AND_ID:CXX,Clang>,$<VERSION_GREATER_EQUAL:$<CXX_COMPILER_VERSION>,23>>:-fno-experimental-new-constant-interpreter>)
target_compile_options(mux_modules PUBLIC ${mux_std_flags})
target_link_libraries(mux_modules PUBLIC chevron tern cairn ${mux_loom_libraries} Boost::asio_core Boost::beast
  OpenSSL::SSL OpenSSL::Crypto)
if(mux_context)
  target_link_libraries(mux_modules PUBLIC Boost::context)
endif()

# The accounts kept between runs: a library of its own, on knot alone, so
# that it builds and is tested without the protocols.
# Outside a release build, Asio completion handlers erased to their
# signature (net.cc, kErasedHandlers): the network operations made once
# each, not once per place awaited. A release build keeps them static.
option(MUX_ERASE_HANDLERS "Outside a release build, erase Asio completion handlers" ON)
target_compile_definitions(mux_modules PUBLIC
  $<$<AND:$<BOOL:${MUX_ERASE_HANDLERS}>,$<NOT:$<CONFIG:Release>>>:MUX_ERASED_HANDLERS>)

# What mux keeps on disk, sealed where asked: below the settings, which read
# and write through it.
add_library(mux_vault)
target_sources(mux_vault PUBLIC FILE_SET CXX_MODULES BASE_DIRS src FILES src/vault.cc)
target_compile_features(mux_vault PUBLIC cxx_std_26)
target_compile_options(mux_vault PUBLIC ${mux_std_flags})
# Local data's encryption: everything kept on disk sealed under a passphrase,
# asked for at every start. Off, the vault is always plain -- no header read,
# nothing locked -- and Storage offers no seal.
option(MUX_LOCAL_ENCRYPTION "Local data encrypted under a passphrase (Storage)" ON)
if(MUX_LOCAL_ENCRYPTION)
  target_compile_definitions(mux_vault PUBLIC MUX_LOCAL_ENCRYPTION)
endif()
target_link_libraries(mux_vault PUBLIC knot splice OpenSSL::Crypto)
# skiff: skiff.model holds the settings and the program's state, and is
# there in every build; the rest of skiff, which draws, only with a window.
# Without one, skiff is built as skiff.model alone, and no Skia is asked for.
# skiff and skiff-widgets say the rest of what they are in their own trees.
# Debug-only sharing remains guarded in skiff. Both configurations need the
# editor menu facts, elapsed-time animation, and held-page binding fixes.
set(mux_skiff_pin ab4986ccdd97e35bb9a52feca7b078e5d2197b65)
cme_declare_port(NAME skiff PROVIDES skiff
  GITHUB_REPOSITORY j4niwzis/skiff
  GIT_TAG ${mux_skiff_pin}
  VERSION 0.1.0)
cme_declare_port(NAME skiff-widgets PROVIDES skiff-widgets skiff_widgets
  GITHUB_REPOSITORY j4niwzis/skiff-widgets
  GIT_TAG 83099e8f9900d16dcc3fecdbbf05a729e957e06d
  VERSION 0.1.0)
# skiff-framework: the window (skiff.platform.window) -- SDL3 makes it and
# brings its input, Skia draws skiff's scene into it -- as any program of
# skiff's has it; only that, not skiff.app (the page).
cme_declare_port(NAME skiff-framework PROVIDES skiff-framework skiff_framework
  GITHUB_REPOSITORY j4niwzis/skiff-framework
  GIT_TAG 874e56f71b40d3983d37d4efae18224a367f5ce7
  VERSION 0.1.0)
# `mux --page`: the same program laid out and painted by an HTML engine
# called directly (Blitz, through skiff.platform.page) -- for measuring it
# against skiff's own. On the desktop.
# Off by default: Blitz is Rust, built with cargo.
cmake_dependent_option(MUX_PAGE "mux --page: shown through Blitz (needs cargo)" OFF "NOT ANDROID" OFF)
# Without Skia: skiff on its stand-in for Skia's types (skia_lite), which
# draws nothing -- mux the page only (Blitz paints it).
option(MUX_SKIA "Skia (off: the page only)" ON)
# The page only: skiff's own window not built, the page what mux shows.
option(MUX_WINDOW "skiff's own window (off: the page only)" ON)
set(MUX_BROWSER OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
  set(MUX_BROWSER ON)
  set(MUX_SKIA OFF CACHE BOOL "Skia" FORCE)
  set(MUX_WINDOW OFF CACHE BOOL "Native window" FORCE)
  set(MUX_PAGE OFF CACHE BOOL "Embedded Blitz page" FORCE)
endif()
if(NOT MUX_SKIA AND NOT MUX_BROWSER)
  set(MUX_WINDOW OFF CACHE BOOL "skiff's own window (off: the page only)" FORCE)
  set(MUX_PAGE ON CACHE BOOL "mux --page: shown through Blitz (needs cargo)" FORCE)
  set(MUX_PAGE ON)
endif()
if(NOT MUX_WINDOW AND NOT MUX_PAGE AND NOT MUX_BROWSER)
  message(FATAL_ERROR "MUX_WINDOW off needs MUX_PAGE: mux would have nothing to show itself in")
endif()
if(MUX_PAGE)
  set(mux_page_option "SKIFF_FRAMEWORK_PAGE ON")
else()
  set(mux_page_option "SKIFF_FRAMEWORK_PAGE OFF")
endif()
cme_options(skiff-framework "SKIFF_FRAMEWORK_APP OFF" "SKIFF_FRAMEWORK_SITE OFF" "SKIFF_FRAMEWORK_WINDOW ON" "${mux_page_option}")
# skiff's options, gathered and said once (cme_options sets them whole).
set(mux_skiff_options)
if(MUX_BROWSER)
  list(APPEND mux_skiff_options "SKIFF_WEB ON" "SKIFF_EMSCRIPTEN_THREADS ON")
endif()
# The page: skiff.web's document is Blitz's; else skiff's own, in memory --
# said either way: an option once given stays in skiff's cache, and a
# build turned from MUX_PAGE ON to OFF went on building Blitz.
if(MUX_PAGE)
  list(APPEND mux_skiff_options "SKIFF_WEB_DOM blitz")
else()
  list(APPEND mux_skiff_options "SKIFF_WEB_DOM memory")
endif()
if(MUX_UI)
  # Skia's features, each an option asking for its component: GL to draw on
  # the GPU (the software renderer is there either way), and the pictures
  # decoded. A system Skia without one is taken where its option is off.
  option(MUX_GL "Draw on the GPU through OpenGL, besides in software" ON)
  option(MUX_PNG "Pictures in PNG" ON)
  option(MUX_JPEG "Pictures in JPEG" ON)
  option(MUX_GIF "Pictures in GIF, played where they move (Skia with Wuffs)" OFF)
  option(MUX_WEBP "Pictures in WebP, played where they move (Skia with libwebp)" OFF)
  # skiff's components as mux draws with them: the system's fonts read from
  # their directory, text shaped by HarfBuzz and laid out by Unicode's rules
  # through alef (Arabic and Hebrew, Indic scripts, emoji sequences, CJK line
  # breaks), GL where asked for, and the pictures mux decodes. skiff asks Skia
  # for what they need; mux asks Skia for nothing itself.
  set(mux_skiff_components fontmgr-directory text-shaping)
  foreach(feature IN ITEMS gl png jpeg gif webp)
    string(TOUPPER ${feature} option_name)
    if(MUX_${option_name})
      list(APPEND mux_skiff_components ${feature})
    endif()
  endforeach()
  # Without Skia: nothing asked of it, skiff on its stand-in.
  if(NOT MUX_SKIA)
    set(mux_skiff_components)
    list(APPEND mux_skiff_options "SKIFF_SKIA OFF")
  endif()
else()
  set(mux_skiff_components)
  list(APPEND mux_skiff_options "SKIFF_UI OFF")
endif()
cme_options(skiff ${mux_skiff_options})
mux_find_package(skiff 0.1.0 COMPONENTS ${mux_skiff_components} REQUIRED)
add_library(mux_config)
# With the protocols' tags and what each keeps in the accounts file: the
# settings read them, and everything above reads the settings.
target_sources(mux_config PUBLIC FILE_SET CXX_MODULES BASE_DIRS src ${mux_generated}
  FILES ${mux_protocol_config} ${mux_enabled_config}
        src/proto/identity.cc src/composition.cc src/proto/tags.cc src/proto/kept.cc src/proto/state.cc src/config_choices.cc src/config_settings.cc src/config_looks.cc src/config_limits.cc src/config_accounts.cc src/config.cc)
target_compile_features(mux_config PUBLIC cxx_std_26)
target_compile_options(mux_config PUBLIC ${mux_std_flags})
target_link_libraries(mux_config PUBLIC knot splice mux_vault skiff::model)
target_link_libraries(mux_modules PUBLIC mux_config splice)
foreach(name IN ITEMS core net http media logic ${mux_protocols})
  add_library(mux_${name} ALIAS mux_modules)
endforeach()

if(MUX_UI)
  # SDL's windowing systems, asked for here as skiff-framework asks for them
  # when it makes the window -- on Linux X11 and Wayland, each a feature of
  # cmake-everywhere's port, built here where the machine has none. SDL is
  # first asked for here: built without them, skiff-framework's ask for more
  # would stop the configure to run it again.
  set(mux_sdl_features)
  if(MUX_WINDOW)
    cme_platform_features(mux_sdl_platform)
    if(mux_sdl_platform STREQUAL "linux")
      set(mux_sdl_features COMPONENTS x11 wayland)
    endif()
  endif()
  mux_find_package(SDL3 REQUIRED ${mux_sdl_features})
  # Sound: voice messages are Opus in Ogg; audio files are that or Vorbis.
  # On a page, no x86 intrinsics: Emscripten says its processor is x86, and
  # opus built its SSE and AVX2 paths into mux.wasm, where they never run.
  if(MUX_BROWSER)
    cme_options(opus "OPUS_DISABLE_INTRINSICS ON")
  endif()
  mux_find_package(Opus REQUIRED)
  mux_find_package(Vorbis REQUIRED)
  # Video, as tdesktop plays it: FFmpeg -- the system's where it has one,
  # else built with only what a chat's videos are in and made of. Off, the
  # client has no FFmpeg, and a video is played by the system's player.
  option(MUX_VIDEO "Videos played in the window, through FFmpeg" ${mux_desktop_default})
  set(mux_video_libraries)
  if(MUX_VIDEO)
    mux_find_package(FFmpeg COMPONENTS mp4 matroska h264 hevc vp9 aac opus mp3 REQUIRED)
    set(mux_video_libraries FFmpeg::avformat FFmpeg::avcodec FFmpeg::swscale FFmpeg::swresample FFmpeg::avutil)
  endif()

  # What the platform gives the window -- its events, dialogs, clipboard,
  # notifications, pushes, sound and video -- in src/platform/, as osu-cpp's
  # client has it: source overlays. For foo.cc, a matching foo_android.cc,
  # foo_web.cc, foo_wasi.cc, foo_freedesktop.cc, foo_windows.cc or
  # foo_macos.cc replaces the common file on that platform; a suffixed file
  # with no common one stands alone, and one may name several platforms
  # (foo_freedesktop_windows_macos.cc). Pieces of an implementation live
  # below platform/<platform>/, and only the chosen platform's enter the
  # build. The choice is made here, and no source says #if about a platform.
  set(MUX_PLATFORM_VARIANT_PATTERN "android|web|wasi|freedesktop|windows|macos")
  if(ANDROID)
    set(MUX_PLATFORM_SUFFIX android)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    set(MUX_PLATFORM_SUFFIX web)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "WASI")
    set(MUX_PLATFORM_SUFFIX wasi)
  elseif(UNIX AND NOT APPLE)
    # The Wayland/X11, D-Bus and xdg desktops: glibc's and musl's, Flatpak,
    # postmarketOS -- not Android.
    set(MUX_PLATFORM_SUFFIX freedesktop)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(MUX_PLATFORM_SUFFIX windows)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(MUX_PLATFORM_SUFFIX macos)
  else()
    # The unsuffixed sources are the generic implementation.
    set(MUX_PLATFORM_SUFFIX "")
  endif()
  set(mux_overlay_regex "_(${MUX_PLATFORM_VARIANT_PATTERN})(_(${MUX_PLATFORM_VARIANT_PATTERN}))*\\.cc$")
  file(GLOB mux_platform_all CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/*.cc")
  set(mux_platform_common ${mux_platform_all})
  list(FILTER mux_platform_common EXCLUDE REGEX "${mux_overlay_regex}")
  set(mux_platform_sources)
  foreach(source IN LISTS mux_platform_common)
    get_filename_component(source_dir "${source}" DIRECTORY)
    get_filename_component(source_name "${source}" NAME_WE)
    set(overlay "${source_dir}/${source_name}_${MUX_PLATFORM_SUFFIX}.cc")
    if(MUX_PLATFORM_SUFFIX AND EXISTS "${overlay}")
      list(APPEND mux_platform_sources "${overlay}")
    else()
      list(APPEND mux_platform_sources "${source}")
    endif()
  endforeach()
  # The suffixed files that name this platform among several, or stand alone.
  foreach(source IN LISTS mux_platform_all)
    get_filename_component(source_name "${source}" NAME)
    if(MUX_PLATFORM_SUFFIX AND source_name MATCHES "${mux_overlay_regex}" AND
       source_name MATCHES "_${MUX_PLATFORM_SUFFIX}(_|\\.cc$)")
      list(APPEND mux_platform_sources "${source}")
    endif()
  endforeach()
  if(MUX_PLATFORM_SUFFIX)
    file(GLOB_RECURSE mux_platform_pieces CONFIGURE_DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/${MUX_PLATFORM_SUFFIX}/*.cc")
    list(APPEND mux_platform_sources ${mux_platform_pieces})
  endif()
  # A video player is an overlay like any other, and it names FFmpeg: a build
  # without video has none to name, and takes the unsuffixed file -- the same
  # calls, saying there is no player -- as osu-cpp does its Vulkan presenter.
  if(NOT MUX_VIDEO)
    list(FILTER mux_platform_sources EXCLUDE REGEX "/platform/video_[^/]*\\.cc$")
    list(APPEND mux_platform_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/video.cc")
  endif()
  list(REMOVE_DUPLICATES mux_platform_sources)
  # Overlays naming this platform replace their common file, also where they
  # name others besides it.
  foreach(source IN LISTS mux_platform_sources)
    get_filename_component(source_name "${source}" NAME)
    if(source_name MATCHES "${mux_overlay_regex}")
      string(REGEX REPLACE "(_(${MUX_PLATFORM_VARIANT_PATTERN}))+\\.cc$" ".cc" common_name "${source_name}")
      list(REMOVE_ITEM mux_platform_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/${common_name}")
    endif()
  endforeach()
  mux_find_package(skiff-widgets 0.1.0 REQUIRED)
  mux_find_package(skiff-framework 0.1.0 REQUIRED)

  # The emoji face the window draws emoji with, as tdesktop has its own:
  # Noto Color Emoji, fetched once at a pinned commit and checked, and put
  # in the binary by emoji_font.c's #embed.
  # Not on a page: the browser draws the words, emoji among them, with its
  # own faces -- the 25 MB were most of mux.wasm's data and drew nothing.
  if(MUX_BROWSER)
    target_sources(mux_modules PRIVATE src/emoji_font_none.c)
  else()
  set(mux_emoji_dir ${CMAKE_BINARY_DIR}/fonts)
  set(mux_emoji_font ${mux_emoji_dir}/NotoColorEmoji-Regular.ttf)
  if(NOT EXISTS ${mux_emoji_font})
    file(DOWNLOAD
      https://raw.githubusercontent.com/google/fonts/142c8963e7606b510c93a644c82a4c4cdeae6ef9/ofl/notocoloremoji/NotoColorEmoji-Regular.ttf
      ${mux_emoji_font}
      EXPECTED_HASH SHA256=4d82a18d8d95f60ba883ce242bbadbf84a576e987745dd7ba38d71c67cff2d73
      TLS_VERIFY ON)
  endif()
  target_sources(mux_modules PRIVATE src/emoji_font.c)
  set_property(SOURCE src/emoji_font.c APPEND PROPERTY COMPILE_OPTIONS --embed-dir=${mux_emoji_dir})
  set_property(SOURCE src/emoji_font.c APPEND PROPERTY OBJECT_DEPENDS ${mux_emoji_font})
  endif()
  # Telegram's chat pattern, as tdesktop lays it over a theme's gradient:
  # its art/background.tgv (GPL-3.0, combined under AGPL-3.0's section 13),
  # fetched once at a pinned commit and checked, and put in the binary by
  # telegram_pattern.cc's #embed.
  set(mux_art_dir ${CMAKE_BINARY_DIR}/art)
  set(mux_pattern ${mux_art_dir}/background.tgv)
  if(NOT EXISTS ${mux_pattern})
    file(DOWNLOAD
      https://raw.githubusercontent.com/telegramdesktop/tdesktop/f59db1026742fedd3b1bcee961b6c62ba9baf3bb/Telegram/Resources/art/background.tgv
      ${mux_pattern}
      EXPECTED_HASH SHA256=3c5ef666d033ce9effe703b80348b9d7363323f0076b2856ec041923c78b0ab8
      TLS_VERIFY ON)
  endif()
  target_sources(mux_modules PRIVATE src/telegram_pattern.cc)
  set_property(SOURCE src/telegram_pattern.cc APPEND PROPERTY COMPILE_OPTIONS --embed-dir=${mux_art_dir})
  set_property(SOURCE src/telegram_pattern.cc APPEND PROPERTY OBJECT_DEPENDS ${mux_pattern})
  target_sources(mux_modules PUBLIC FILE_SET CXX_MODULES BASE_DIRS src ${mux_generated}
    FILES ${mux_protocol_ui} ${mux_enabled_ui} ${mux_plugin_ui} ${mux_plugins_ui} ${mux_plugin_ui_top} ${mux_plugins_ui_top} ${mux_platform_sources} src/ui.cc
          src/kept_root.cc src/ui_base.cc src/ui_messages.cc src/ui_lists.cc src/ui/base.cc src/ui/requests.cc src/ui/icons.cc src/ui/avatars.cc src/ui/controls.cc src/ui/themes.cc src/ui/names.cc src/ui/html.cc src/ui/chat_list.cc src/ui/list_shown.cc src/ui/row_pieces.cc src/ui/message_pieces.cc src/ui/message_media.cc src/ui/message_text.cc src/ui/message.cc src/ui/header.cc src/ui/info_common.cc src/ui/info_cards.cc src/ui/info_explore.cc src/ui/info.cc src/ui/composer.cc src/ui/timeline.cc src/ui/shaping.cc src/ui/conversations_side.cc src/ui/conversations_screen.cc src/ui/conversations.cc src/ui/forms.cc src/ui/pages.cc src/ui/account_forms.cc src/ui/add_account.cc src/ui/accounts.cc src/ui/drawer.cc src/ui/settings_pages.cc src/ui/appearance.cc src/ui/settings.cc src/ui/emoji_kept.cc src/ui/emoji_panels.cc src/ui/context_menu.cc src/ui/sending.cc src/ui/window.cc
          src/proto/ui.cc)
  target_sources(mux_modules PRIVATE ${mux_protocol_ui_impl})
  target_link_libraries(mux_modules PUBLIC SDL3::SDL3 skiff::skiff skiff::widgets skiff::window Opus::opus Vorbis::vorbisfile
    ${mux_video_libraries} ${mux_plugin_libraries})
  if(WIN32)
    if(MSVC)
      target_link_options(mux_modules INTERFACE $<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:LINKER:/STACK:8388608>)
    else()
      target_link_options(mux_modules INTERFACE $<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:LINKER:--stack,8388608>)
    endif()
  elseif(APPLE)
    target_link_options(mux_modules INTERFACE $<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:LINKER:-stack_size,0x800000>)
  endif()
  if(MUX_BROWSER)
    add_executable(mux src/main.cc src/main_web.cc)
  elseif(ANDROID)
    add_library(mux SHARED src/main.cc src/main_android.cc)
    # NativeActivity runs on a small pthread stack. Catch large startup
    # locals before packaging an APK that crashes at function entry.
    set_property(SOURCE src/main.cc APPEND PROPERTY COMPILE_OPTIONS
      -Wframe-larger-than=65536 -Werror=frame-larger-than)
    target_sources(mux_modules PRIVATE src/android_runtime.cc)
    target_link_options(mux PRIVATE ${MUX_ANDROID_LINK_OPTIONS})
    # logcat: mux's stderr given to it (main_android.cc).
    target_link_libraries(mux PRIVATE log)
    if(MANDK_ROOT)
      target_link_libraries(mux PRIVATE c++ c++abi unwind)
    endif()
    include(cmake/android-apk.cmake)
    mux_add_android_apk(mux)
  else()
    add_executable(mux src/main.cc src/main_desktop.cc)
  endif()
  # What runs the program: skiff's own window, unless mux is the page only.
  if(MUX_BROWSER)
    target_sources(mux PRIVATE src/window_host_off.cc src/browser_host.cc)
    target_link_libraries(mux PRIVATE skiff::browser)
    include(cmake/browser.cmake)
  elseif(MUX_WINDOW)
    target_sources(mux PRIVATE src/window_host.cc)
  else()
    target_sources(mux PRIVATE src/window_host_off.cc)
  endif()
  # What `--page` runs: the page, where it is built; else a word that it is not.
  if(MUX_BROWSER)
    # browser_host.cc supplies the page host through the browser's DOM.
  elseif(MUX_PAGE)
    target_sources(mux PRIVATE src/page_host.cc)
    target_link_libraries(mux PRIVATE skiff::page)
  else()
    target_sources(mux PRIVATE src/page_host_off.cc)
  endif()
  # Outside a release build, the accounts each in a unit of its own, beside
  # network.cc, built in parallel; a release build instantiates them where
  # they are used, in network.cc's unit, all of them in the optimiser's sight.
  set(mux_split $<NOT:$<CONFIG:Release>>)
  target_compile_definitions(mux PRIVATE $<${mux_split}:MUX_SPLIT_ACCOUNTS>)
  set(mux_split_sources ${mux_protocol_split})
  list(TRANSFORM mux_split_sources PREPEND "$<${mux_split}:")
  list(TRANSFORM mux_split_sources APPEND ">")
  target_sources(mux PRIVATE ${mux_split_sources})
  # The program's parts and what they share -- its network, its demo, what it
  # keeps on disk, the requests of its window, the names it reads, each part
  # of what it does, the protocols' glue: module units that import the UI and
  # the accounts and instantiate little -- a target of their own.
  add_library(mux_app OBJECT)
  target_sources(mux_app PUBLIC FILE_SET CXX_MODULES BASE_DIRS src ${mux_generated}
    FILES ${mux_protocol_app} ${mux_enabled_demo} ${mux_enabled_app} ${mux_plugin_app} ${mux_plugins_app}
          src/app/sink.cc ${mux_generated}/proto/accounts.cc src/proto/demo.cc src/app/network.cc src/app/workers.cc src/app/demo.cc
          src/app/store.cc src/app/requests.cc src/app/words.cc src/app/kept.cc src/app/services.cc src/app/pictures.cc src/app/drafts.cc
          src/app/reading.cc src/app/commands.cc src/app/outbox.cc src/app/settings.cc src/app/menu.cc src/app/notices.cc
          src/app/rooms.cc src/app/preferences.cc src/app/manage.cc src/app/looks.cc src/app/jumps.cc src/app/chat_view.cc src/app/chat_list.cc src/app/accounts.cc
          src/app/local_data.cc src/app/history.cc src/proto/app.cc)
  target_sources(mux_app PRIVATE src/app/shown_binding.cc)
  target_compile_definitions(mux_app PUBLIC $<${mux_split}:MUX_SPLIT_ACCOUNTS>)
  target_link_libraries(mux_app PUBLIC mux_modules)
  # The kept settings model, made once (extern in mux.app.kept).
  target_sources(mux_app PRIVATE src/app/model_kept.cc)
  # The program itself: its module, beside its implementation units.
  target_sources(mux PRIVATE FILE_SET CXX_MODULES BASE_DIRS src FILES src/app/program.cc)
  # What the program does, a part each: the module's implementation units.
  target_sources(mux PRIVATE
    src/app/program_core.cc src/app/program_lifetime.cc src/app/program_media.cc
    src/app/program_chats.cc src/app/program_links.cc src/app/program_accounts.cc
    src/app/program_settings.cc src/app/program_sending.cc src/app/program_refresh.cc
    src/app/scene.cc)
  target_link_libraries(mux PRIVATE mux_app mux_modules)
  # How many of the program's units -- its parts and its own, each importing
  # all of the UI and the accounts -- compile at once: as many as the build
  # runs, by default. CI sets 1: four at once ran its 16 GB runner out of
  # memory near the end of the build, and it was shut down ("received a
  # shutdown signal") with nothing said.
  set(MUX_PROGRAM_JOBS 0 CACHE STRING "How many of the program's units compile at once; 0: as many as the build runs")
  if(MUX_PROGRAM_JOBS GREATER 0)
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS mux_program=${MUX_PROGRAM_JOBS})
    set_property(TARGET mux mux_app PROPERTY JOB_POOL_COMPILE mux_program)
  endif()
endif()

if(MUX_CLI)
  add_executable(mux-cli ${mux_generated}/proto/cli.cc)
  target_link_libraries(mux-cli PRIVATE mux_modules)
endif()

if(MUX_TESTS)
  enable_testing()
  add_subdirectory(test)
endif()

# One std module in the whole build. CMake builds std -- and every library
# of modules imported -- once more for each set of flags an importer is
# compiled with; where those copies meet in one unit, clang 23 does not
# refuse it but mixes their declarations up (std::forward found as
# uintmax_t) and crashes, as proto/matrix/app/accounts_events.cc, pictures.cc and
# ui_test.cc did in a release build. So every library of modules in the
# build -- the family's, skiff's, googletest's, whatever is fetched -- gets
# the same standard and flags as mux's own: one set of flags, one std,
# each module built once.
function(mux_targets_under dir out)
  get_property(found DIRECTORY ${dir} PROPERTY BUILDSYSTEM_TARGETS)
  get_property(subdirectories DIRECTORY ${dir} PROPERTY SUBDIRECTORIES)
  foreach(subdirectory IN LISTS subdirectories)
    mux_targets_under(${subdirectory} more)
    list(APPEND found ${more})
  endforeach()
  set(${out} ${found} PARENT_SCOPE)
endfunction()
mux_targets_under(${CMAKE_CURRENT_SOURCE_DIR} mux_all_targets)
foreach(target IN LISTS mux_all_targets)
  get_target_property(module_sets ${target} CXX_MODULE_SETS)
  get_target_property(imported ${target} IMPORTED)
  # CMake 4.4 includes STANDARD_REQUIRED and EXTENSIONS in its BMI
  # compatibility key, even when the resulting -std flag is identical.
  # Include mux's libraries and test executables: normalising only fetched
  # module libraries leaves them on a different std BMI from their users.
  get_target_property(kind ${target} TYPE)
  if(NOT imported AND kind MATCHES "^(EXECUTABLE|STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY|OBJECT_LIBRARY)$")
    set_target_properties(${target} PROPERTIES
      INTERPROCEDURAL_OPTIMIZATION OFF INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
  endif()
  if(NOT imported AND (module_sets OR
      (target MATCHES "^mux" AND kind MATCHES "^(EXECUTABLE|STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY|OBJECT_LIBRARY)$")))
    set_target_properties(${target} PROPERTIES
      CXX_STANDARD 26 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  endif()
  if(module_sets AND NOT imported AND NOT target MATCHES "^mux")
    target_compile_options(${target} PUBLIC ${mux_std_flags})
  endif()
endforeach()

if(MUX_UI)
  include(cmake/about.cmake)
endif()
