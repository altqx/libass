project(
    'libass',
    'c',
    license: 'ISC',
    meson_version: '>= 0.64.0',
    default_options: [
        'c_std=gnu99',
        'buildtype=debugoptimized',
        'warning_level=2',
        'default_library=static',
    ],
    version: files('RELEASEVERSION'),
)

conf = configuration_data()
deps = []
png_deps = []

host_system = host_machine.system()

# Compiler setup

cc = meson.get_compiler('c')

cc_warnings = []
cc_features = []

if cc.get_id() == 'clang-cl'
    cc_features += '/clang:-fno-math-errno'
elif cc.get_id() != 'msvc'
    cc_features += ['-D_GNU_SOURCE', '-D_XPLATFORM_SOURCE', '-fno-math-errno']
endif

if cc.get_argument_syntax() == 'gcc'
    cc_warnings += [
        '-Wno-sign-compare',
        '-Wno-unused-parameter',
        '-Werror-implicit-function-declaration',
        '-Wstrict-prototypes',
        '-Wpointer-arith',
        '-Wredundant-decls',
        '-Wno-missing-field-initializers',
        '-Wformat-non-iso',
        '-Werror=format-non-iso',
    ]
elif cc.get_id() == 'msvc'
    cc_warnings += [
        '/we4013', # implicit function definition
        '/we4775', # non-standard format strings
        '/we4317', # not enough arguments for format string
        '/we4473', # same as above
        '/we4474', # too many arguments for format string
    ]
endif

add_project_arguments(
    cc.get_supported_arguments(cc_warnings + cc_features),
    language: 'c',
)

# Configuration

str_check_functions = ['strdup', 'strndup']

foreach name : str_check_functions
    if (
        cc.has_function(name)
        and cc.has_header_symbol('string.h', name, args: cc_features)
    )
        conf.set('HAVE_@0@'.format(name.to_upper()), 1)
    endif
endforeach

if (
    cc.has_function('fstat')
    and cc.has_header_symbol(
        'sys/stat.h',
        'fstat',
        args: cc_features,
        prefix: '#include <sys/types.h>',
    )
)
    conf.set('HAVE_FSTAT', 1)
endif

# Needed to render events on several threads
if cc.links(
    '''
    #include <stdatomic.h>
    int main(void) {
        atomic_uint i; atomic_bool b;
        atomic_init(&i, 0); atomic_init(&b, 0);
        return atomic_fetch_add_explicit(&i, 1, memory_order_relaxed) +
               atomic_exchange_explicit(&b, 1, memory_order_acquire);
    }
    ''',
    name: 'C11 atomics',
)
    conf.set('HAVE_C11_ATOMICS', 1)
endif

# Dependencies

deps += cc.find_library('m', required: false)

iconv_dep = dependency('iconv', required: false)
if iconv_dep.found()
    deps += iconv_dep
    conf.set('CONFIG_ICONV', 1)
endif

deps += dependency(
    'freetype2',
    version: '>= 9.17.3',
    default_options: ['harfbuzz=disabled'],
)

deps += dependency(
    'fribidi',
    version: '>= 0.19.1',
    default_options: ['docs=false', 'tests=false'],
)

harfbuzz_options = [
    'tests=disabled',
    'cairo=disabled',
    'gobject=disabled',
    'glib=disabled',
    'freetype=disabled',
]
deps += dependency(
    'harfbuzz',
    version: '>= 1.2.3',
    default_options: harfbuzz_options,
)

libunibreak_dep = dependency(
    'libunibreak',
    version: '>= 1.1',
    required: get_option('libunibreak'),
)
if libunibreak_dep.found()
    deps += libunibreak_dep
    conf.set('CONFIG_UNIBREAK', 1)
endif

png_dep = dependency(
    'libpng',
    version: '>= 1.2.0',
    required: get_option('test').enabled() or get_option('compare').enabled())
if png_dep.found()
    png_deps += png_dep
    conf.set('CONFIG_LIBPNG', 1)
endif

font_providers = []

fontconfig_dep = dependency(
    'fontconfig',
    version: '>= 2.10.92',
    required: get_option('fontconfig'),
)
fontconfig = fontconfig_dep.found()
if fontconfig
    deps += fontconfig_dep
    conf.set('CONFIG_FONTCONFIG', 1)
    font_providers += ['Fontconfig']
endif

# Core Text
coretext = false
if not get_option('coretext').disabled()
    appservices_dep = dependency(
        'appleframeworks',
        modules: ['ApplicationServices', 'CoreFoundation'],
        required: false,
    )
    # this intentionally includes a leading newline
    coretext_check = '''
        int main(void) {
            CTFontDescriptorCopyAttribute(NULL, kCTFontNameAttribute);
            return 0;
        }
    '''
    appservices_snippet = (
        '#include <ApplicationServices/ApplicationServices.h>' + coretext_check
    )

    if appservices_dep.found() and cc.compiles(appservices_snippet)
        deps += appservices_dep
        conf.set('CONFIG_CORETEXT', 1)
        coretext = true
        font_providers += ['Core Text']
    else
        coretext_dep = dependency(
            'appleframeworks',
            modules: ['CoreText', 'CoreFoundation'],
            required: false,
        )
        coretext_snippet = '#include <CoreText/CoreText.h>' + coretext_check
        if coretext_dep.found() and cc.compiles(coretext_snippet)
            deps += coretext_dep
            conf.set('CONFIG_CORETEXT', 1)
            coretext = true
            font_providers += ['Core Text']
        endif
    endif
endif

# DirectWrite
directwrite = false
if not get_option('directwrite').disabled()
    if cc.has_header('windows.h', required: false)
        directwrite = true
        conf.set('CONFIG_DIRECTWRITE', 1)
        code = '''#include <windows.h>
            #if WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_DESKTOP)
            #error Win32 desktop APIs are available
            #endif'''
        if cc.compiles(code)
            # WinRT/UWP/app build: GDI and LoadLibrary are unavailable,
            # but DirectWrite is always present
            deps += cc.find_library('dwrite', required: true)
            font_providers += ['DirectWrite (WinRT/UWP)']
        else
            # Win32/desktop build: GDI is always present;
            # DirectWrite is optional but can be loaded via LoadLibrary
            deps += cc.find_library('gdi32', required: true)
            font_providers += ['DirectWrite and GDI (Win32)']
        endif
    endif
endif

if get_option('directwrite').enabled() and directwrite == false
    error(
        'DirectWrite support was requested, but it was not found.',
    )
endif

if get_option('coretext').enabled() and coretext == false
    error(
        'Core Text support was requested, but it was not found.',
    )
endif

if get_option('require-system-font-provider')
    if font_providers.length() == 0
        error(
            'At least one of DirectWrite (Windows-exclusive), ' +
            'Core Text (Apple-exclusive), or Fontconfig is required. ' +
            'If you really want to compile without a system font ' +
            'provider, set -Drequire-system-font-provider=false',
        )
    endif
else
    if font_providers.length() == 0
        font_providers += 'none'
    endif
endif

# ASM
enable_asm = false
# used in libass/meson.build
asm_is_nasm = false
asm_is_clang = false
asm_args = []
asm_clang = []
asm_clang_args = []

# ASM architecture variables
asm_option = get_option('asm')
cpu_family = host_machine.cpu_family()
if cpu_family.startswith('x86')
    generic_cpu_family = 'x86'
else
    generic_cpu_family = cpu_family
endif

if not asm_option.disabled()
    if generic_cpu_family == 'x86'
        asm_is_nasm = add_languages(
            'nasm',
            required: false,
            native: false,
        )
        if not asm_is_nasm or meson.get_compiler('nasm').get_id() != 'nasm'
            warning(
                'nasm was not found; ASM functions are disabled. Install nasm ' +
                '>= 2.10 for a significantly faster libass build.',
            )
        else
            nasm_ver = meson.get_compiler('nasm').version()
            if nasm_ver.version_compare('< 2.10')
                warning(
                    'nasm is too old (found @0@); ASM functions are disabled. '.format(
                        nasm_ver,
                    ) + 'Install nasm >= 2.10 for a significantly faster libass build.',
                )
                asm_is_nasm = false
            endif
        endif
        enable_asm = asm_is_nasm
        if enable_asm
            conf.set('ARCH_X86', 1)
            nasm_args = ['-Dprivate_prefix=ass', '-DPIC=1']

            if cpu_family == 'x86_64'
                conf.set('ARCH_X86_64', 1)
                nasm_args += '-DARCH_X86_64=1'
            else
                nasm_args += '-DARCH_X86_64=0'
            endif

            if host_system in ['windows', 'cygwin']
                if cpu_family == 'x86'
                    nasm_args += '-DPREFIX'
                endif
            elif host_system == 'darwin'
                nasm_args += ['-DPREFIX', '-DSTACK_ALIGNMENT=16']
            elif host_system in ['linux', 'sunos', 'haiku', 'gnu', 'android']
                nasm_args += ['-DSTACK_ALIGNMENT=16']
            elif host_system == 'dragonfly' or host_system.endswith('bsd')
                nasm_args += []
            else
                error(
                    'Please contact libass upstream to figure out if ASM support ' +
                    'for your platform @0@ can be added. '.format(host_system) +
                    'In the meantime you will need to use -Dasm=disabled.',
                )
            endif

            # Convert SSE asm into (128-bit) AVX when compiler flags are set to use AVX instructions
            if cc.get_define('__AVX__').strip() != ''
                nasm_args += '-DFORCE_VEX_ENCODING=1'
            endif

            add_project_arguments(nasm_args, language: 'nasm')
        endif
    elif generic_cpu_family == 'aarch64'
        enable_asm = true
        if host_system == 'darwin'
            asm_args += '-DPREFIX'
        elif host_system == 'windows' and cc.get_argument_syntax() == 'msvc' and cc.get_id() != 'clang-cl'
            # MSVC cannot compile GNU-style AArch64 .S sources; assemble them
            # with clang (used in libass/meson.build and checkasm/meson.build)
            asm_clang = find_program('clang', required: false)
            if asm_clang.found()
                asm_is_clang = true
                asm_clang_args = [
                    '--target=arm64-pc-windows-msvc',
                    '-I' + meson.project_build_root(),
                    '-I' + (meson.project_source_root() / 'libass'),
                ]
            else
                warning(
                    'clang was not found; ASM functions are disabled. MSVC ' +
                    'cannot build the AArch64 assembly; install clang for a ' +
                    'significantly faster libass build.',
                )
                enable_asm = false
            endif
        endif
        if enable_asm
            conf.set('ARCH_AARCH64', 1)
        endif
    else
        warning(
            'Assembly optimizations are not yet supported for the "@0@" architecture; disabling.'.format(
                cpu_family,
            ),
        )
    endif

    if enable_asm
        conf.set('CONFIG_ASM', 1)
    elif asm_option.enabled()
        error(
            'Assembly was requested, but cannot be built; see prior messages.',
        )
    endif
endif

conf.set('CONFIG_LARGE_TILES', get_option('large-tiles').to_int())

conf.set('CONFIG_SOURCEVERSION', '"meson, commit: @VCS_TAG@"')

config_h_in = configure_file(output: 'config.h.in.in', configuration: conf)

config_h_intermediate = vcs_tag(
    command: [
        'git',
        'describe',
        '--tags',
        '--long',
        '--always',
        '--broken',
        '--abbrev=40',
    ],
    fallback: '@VCS_TAG_FALLBACK@',
    input: config_h_in,
    output: 'config.h.in',
)

# Fallback command for older git versions (< 2.13.0) that don't support --broken
config_h = vcs_tag(
    command: [
        'git',
        'describe',
        '--tags',
        '--long',
        '--always',
        '--dirty',
        '--abbrev=40',
    ],
    replace_string: '@VCS_TAG_FALLBACK@',
    fallback: 'failed to determine (>= @0@)'.format(meson.project_version()),
    input: config_h_intermediate,
    output: 'config.h',
)

incs = include_directories('.', 'libass')

subdir('libass')

default_library = get_option('default_library')

if default_library == 'both'
    libass_for_tools = libass.get_static_lib()
else
    libass_for_tools = libass
endif

if get_option('test').enabled()
    subdir('test')
endif
if get_option('compare').enabled()
    subdir('compare')
endif
if get_option('profile').enabled()
    subdir('profile')
endif
if get_option('fuzz').enabled()
    subdir('fuzz')
endif
if get_option('checkasm').require(enable_asm).allowed()
    subdir('checkasm')
endif

# libass.pc
pkg = import('pkgconfig')
pkg.generate(
    libass,
    name: 'libass',
    description: 'libass is an SSA/ASS subtitles rendering library',
)
# `libass_dep` comes from subdir('libass')
meson.override_dependency('libass', libass_dep)

if default_library != 'static' and host_system != 'windows'
    warning(
        'this build does not properly support symbol visibility and the resulting shared lib is not suitable for distribution!',
    )
endif

summary('Font providers', font_providers)
summary('ASM optimizations', enable_asm, bool_yn: true)
