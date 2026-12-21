#!/usr/bin/env bash

set -Eeo pipefail

# macOS 自带的 Bash 3.2 会在 nounset 模式下把空数组视为未定义。
# Bash 4.4 起已修复该行为；新版本继续启用 nounset 检查。
if ((BASH_VERSINFO[0] > 4 || (BASH_VERSINFO[0] == 4 && BASH_VERSINFO[1] >= 4))); then
    set -u
fi

show_help() {
    cat <<'EOF'
配置并构建 CrossRemoteDesktop（Linux / macOS 原生架构）。

用法:
  ./build.sh [选项] [-- <额外 CMake 配置参数>...]

选项:
  -c, --configuration <配置>    Debug 或 Release，默认为 Debug
  -B, --build-directory <目录> 构建根目录，两个配置共用 <目录>/<平台>
                              相对路径以项目根目录为基准（默认：build）
  -t, --target <目标>          构建指定目标；可重复使用
  -j, --jobs <数量>            并行任务数，范围 0..1024；0 表示使用 CMake 默认值
                              （默认：0）
      --run-tests              构建成功后运行 CTest
      --test-label <标签>      仅运行指定标签的测试
      --test-regex <正则>      仅运行名称匹配正则的测试
      --configure-only         仅执行 CMake 配置
      --skip-configure         跳过配置，直接使用已有的多配置工程
      --rebuild                重新配置后仅清理和重建所选配置的构建产物
                               不能与 --skip-configure 或 --configure-only 合用
  -G, --generator <生成器>     Linux 仅支持 Ninja Multi-Config，macOS 仅支持 Xcode
      --qt-root <目录>         Qt SDK 根目录；相对路径以调用目录为基准
      --prefix-path <目录>     额外 CMAKE_PREFIX_PATH；可重复，相对路径以调用目录为基准
      --cmake-argument <参数>  额外 CMake 配置参数；可重复使用
  -h, --help                   显示帮助

示例:
  ./build.sh
  ./build.sh --configuration Release --target CrossRemoteDesktop --jobs 8
  ./build.sh --rebuild --configuration Release
  ./build.sh --run-tests
  ./build.sh --target test_passwordcrypto --run-tests --test-regex PasswordCryptoTest
  # Linux Qt SDK
  ./build.sh --qt-root "$HOME/Qt/6.9.3/gcc_64"
  ./build.sh --qt-root "$HOME/Qt/6.9.3/gcc_64" \
    --prefix-path "$HOME/.local/share/crossrd-linux-sdk/usr"
  # macOS Qt SDK
  ./build.sh --qt-root "$HOME/Qt/6.9.3/macos"
  ./build.sh --cmake-argument '-DENABLE_SANITIZERS=address'

说明:
  默认程序输出到 bin/<配置小写>/<平台>，自定义构建根时输出到 <目录>/bin/<配置小写>/<平台>。
  同一架构和工具链共用一份 CMake 缓存，切换工具链或架构请另选 -B 目录。
  默认增量构建。--rebuild 可与 --target、--run-tests 合用，保留共享工程、另一配置、用户数据及发布包。
  源码和构建目录由脚本指定，请勿使用额外 CMake 参数覆盖 -S 或 -B。
  macOS 当前仅支持宿主机原生单架构，并需要先补齐对应架构的 third_party 缓存。
EOF
}

die() {
    printf '错误：%s\n' "$*" >&2
    exit 2
}

is_script_option() {
    case "$1" in
        --*|-c|-B|-t|-j|-G|-h) return 0 ;;
        *) return 1 ;;
    esac
}

is_blank() {
    [[ -z "${1//[[:space:]]/}" ]]
}

require_value() {
    local option=$1
    local value=${2-}
    if [[ -z "$value" ]] || is_script_option "$value"; then
        die "选项 ${option} 缺少参数；以 -- 开头的值请使用 ${option}=<值>。"
    fi
}

resolve_path() {
    local path=$1
    local base_directory=$2
    if [[ "$path" == /* ]]; then
        printf '%s\n' "$path"
    else
        printf '%s\n' "${base_directory}/${path}"
    fi
}

# 逐段检查原始路径，不能先折叠可能经过符号链接的 ..。
resolve_build_root() {
    local path=$1 current='' part
    local -a parts
    case "$path" in
        *';'*|*\\*|*$'\r'*|*$'\n'*) die "构建根目录包含不支持的字符：$path" ;;
    esac
    [[ "$path" == /* ]] || path="${project_root}/${path}"
    IFS=/ read -r -a parts <<< "$path"
    for part in "${parts[@]}"; do
        case "$part" in
            ''|.) continue ;;
            ..) current=${current%/*}; continue ;;
        esac
        current="${current}/${part}"
        if [[ -L "$current" ]]; then
            # macOS 的临时路径通常通过系统链接进入 /private。
            if [[ "$platform_name" == macOS && ( "$current" == /tmp || "$current" == /var ) &&
                  "$(cd -P -- "$current" && pwd -P)" == "/private${current}" ]]; then
                current="/private${current}"
            else
                die "构建路径包含符号链接：$current"
            fi
        fi
    done
    [[ -n "$current" && "$current" != "$project_root" ]] ||
        die '构建根目录不能是文件系统根目录或源码根目录。请使用 -B build 或其他独立目录。'
    printf '%s\n' "$current"
}

run_command() {
    printf '\n>'
    printf ' %q' "$@"
    printf '\n'
    "$@"
}

configuration='Debug'
build_directory='build'
jobs='0'
run_tests=false
configure_only=false
skip_configure=false
rebuild=false
generator=''
qt_root=''
test_label=''
test_regex=''
targets=()
prefix_paths=()
cmake_arguments=()

while (($# > 0)); do
    case "$1" in
        -c|--configuration)
            require_value "$1" "${2-}"
            configuration=$2
            shift 2
            ;;
        --configuration=*)
            configuration=${1#*=}
            shift
            ;;
        -B|--build-directory)
            require_value "$1" "${2-}"
            build_directory=$2
            shift 2
            ;;
        --build-directory=*)
            build_directory=${1#*=}
            shift
            ;;
        -t|--target)
            require_value "$1" "${2-}"
            targets+=("$2")
            shift 2
            ;;
        --target=*)
            targets+=("${1#*=}")
            shift
            ;;
        -j|--jobs)
            require_value "$1" "${2-}"
            jobs=$2
            shift 2
            ;;
        --jobs=*)
            jobs=${1#*=}
            shift
            ;;
        --run-tests)
            run_tests=true
            shift
            ;;
        --test-label)
            require_value "$1" "${2-}"
            test_label=$2
            shift 2
            ;;
        --test-label=*)
            test_label=${1#*=}
            shift
            ;;
        --test-regex)
            require_value "$1" "${2-}"
            test_regex=$2
            shift 2
            ;;
        --test-regex=*)
            test_regex=${1#*=}
            shift
            ;;
        --configure-only)
            configure_only=true
            shift
            ;;
        --skip-configure)
            skip_configure=true
            shift
            ;;
        --rebuild)
            rebuild=true
            shift
            ;;
        -G|--generator)
            require_value "$1" "${2-}"
            generator=$2
            shift 2
            ;;
        --generator=*)
            generator=${1#*=}
            shift
            ;;
        --qt-root)
            require_value "$1" "${2-}"
            qt_root=$2
            shift 2
            ;;
        --qt-root=*)
            qt_root=${1#*=}
            shift
            ;;
        --prefix-path)
            require_value "$1" "${2-}"
            prefix_paths+=("$2")
            shift 2
            ;;
        --prefix-path=*)
            prefix_paths+=("${1#*=}")
            shift
            ;;
        --cmake-argument)
            require_value "$1" "${2-}"
            cmake_arguments+=("$2")
            shift 2
            ;;
        --cmake-argument=*)
            cmake_arguments+=("${1#*=}")
            shift
            ;;
        -h|--help)
            show_help
            exit 0
            ;;
        --)
            shift
            while (($# > 0)); do
                cmake_arguments+=("$1")
                shift
            done
            ;;
        *)
            die "未知参数：$1。使用 --help 查看用法。"
            ;;
    esac
done

case "$configuration" in
    Debug) configuration_directory='debug' ;;
    Release) configuration_directory='release' ;;
    *) die "无效构建配置：${configuration}。" ;;
esac

if is_blank "$build_directory"; then
    die '构建目录不能为空。'
fi
jobs_input=$jobs
if [[ ! "$jobs" =~ ^[0-9]+$ ]]; then
    die "并行任务数必须是 0..1024 的整数：${jobs}。"
fi
jobs=${jobs#"${jobs%%[!0]*}"}
if [[ -z "$jobs" ]]; then
    jobs=0
fi
if ((${#jobs} > 4)); then
    die "并行任务数必须是 0..1024 的整数：${jobs_input}。"
fi
if ((${#jobs} == 4)) && [[ "$jobs" > '1024' ]]; then
    die "并行任务数必须是 0..1024 的整数：${jobs_input}。"
fi
if [[ "$configure_only" == true && "$skip_configure" == true ]]; then
    die '--configure-only 与 --skip-configure 不能同时使用。'
fi
if [[ "$configure_only" == true && "$run_tests" == true ]]; then
    die '--configure-only 与 --run-tests 不能同时使用。'
fi
if [[ "$rebuild" == true && ( "$skip_configure" == true || "$configure_only" == true ) ]]; then
    die '--rebuild 不能与 --skip-configure 或 --configure-only 同时使用。'
fi
for target in "${targets[@]}"; do
    if is_blank "$target"; then
        die '目标名不能为空。'
    fi
    if [[ "$target" == */ || "$target" == *\\ ]]; then
        die "目标名不能以斜杠结尾：${target}。"
    fi
done
for cmake_argument in "${cmake_arguments[@]}"; do
    if is_blank "$cmake_argument"; then
        die '--cmake-argument 不能为空。'
    fi
    if [[ "$cmake_argument" =~ ^[[:space:]]*-([BSHPEG]|-(build|install|preset|fresh)(=|$)) ||
          "$cmake_argument" =~ ^(-D[[:space:]]*)?(CMAKE_(HOME_DIRECTORY|CACHEFILE_DIR|SOURCE_DIR|BINARY_DIR|BUILD_TYPE|CONFIGURATION_TYPES|CROSS_CONFIGS|DEFAULT_CONFIGS|DEFAULT_BUILD_TYPE|GENERATOR)|UD_BUILD_ROOT|UD_PLATFORM)(:[^=]+)?= ]]; then
        die "额外 CMake 参数不能覆盖脚本的 -S、-B、-G 或配置模式：$cmake_argument"
    fi
done

case "$(uname -s)" in
    Linux) platform_name='Linux'; platform_directory=linux; required_generator='Ninja Multi-Config' ;;
    Darwin) platform_name='macOS'; platform_directory=macos; required_generator='Xcode' ;;
    *) die 'build.sh 仅支持 Linux 和 macOS；Windows 请使用 build.ps1。' ;;
esac
if [[ -n "$generator" && "$generator" != "$required_generator" ]]; then
    die "$platform_name 仅支持 $required_generator，无法使用 $generator。"
fi
generator=$required_generator

invocation_directory=$(pwd -P)
script_directory=$(cd -- "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
readonly invocation_directory script_directory platform_name
readonly project_root=$script_directory
build_root_path=$(resolve_build_root "$build_directory")
build_path="${build_root_path}/${platform_directory}"
bin_root="${build_root_path}/bin"
if [[ "$build_root_path" == "$project_root/build" ]]; then
    bin_root="$project_root/bin"
fi
output_directory="${bin_root}/${configuration_directory}/${platform_directory}"
for entry in "$build_path" "$build_path/CMakeCache.txt" "$build_path/CMakeFiles" \
             "$bin_root" "$bin_root"/{debug,release} "$bin_root"/{debug,release}/"$platform_directory"; do
    [[ ! -L "$entry" ]] || die "构建路径包含符号链接：$entry"
done

# Changing a compiler can make CMake reset an existing cache. A shared tree
# must keep its original toolchain even when configuring a different target.
if [[ -f "$build_path/CMakeCache.txt" ]]; then
    for ((i=0; i<${#cmake_arguments[@]}; ++i)); do
        argument=${cmake_arguments[i]}
        case "$argument" in
            --toolchain) argument="CMAKE_TOOLCHAIN_FILE=${cmake_arguments[i+1]-}" ;;
            --toolchain=*) argument="CMAKE_TOOLCHAIN_FILE=${argument#*=}" ;;
        esac
        if [[ "$argument" =~ ^(-D[[:space:]]*)?(CMAKE_(TOOLCHAIN_FILE|C_COMPILER|CXX_COMPILER|OBJCXX_COMPILER|OSX_ARCHITECTURES|SYSTEM_PROCESSOR))(:[^=]+)?=(.*)$ ]]; then
            key=${BASH_REMATCH[2]}
            requested=${BASH_REMATCH[5]}
            cached=$(sed -n "s/^$key:[^=]*=//p" "$build_path/CMakeCache.txt")
            if [[ "$requested" != "$cached" && ! "$requested" -ef "$cached" ]]; then
                die "已有共享工程的 $key 不匹配，请另选 -B 目录。"
            fi
        fi
    done
fi

cmake_command=$(command -v cmake) || die '未找到 cmake，请先安装 CMake 3.21+。'
ctest_command=''
if [[ "$run_tests" == true ]]; then
    ctest_command=$(command -v ctest) || die '未找到 ctest，请先安装 CMake/CTest。'
fi

resolved_prefix_paths=()
if ! is_blank "$qt_root"; then
    resolved_prefix_paths+=("$(resolve_path "$qt_root" "$invocation_directory")")
fi
for prefix_path in "${prefix_paths[@]}"; do
    if is_blank "$prefix_path"; then
        die 'CMAKE_PREFIX_PATH 目录不能为空。'
    fi
    resolved_prefix_paths+=("$(resolve_path "$prefix_path" "$invocation_directory")")
done

prefix_path_value=''
if ((${#resolved_prefix_paths[@]} > 0)); then
    prefix_path_value=$(IFS=';'; printf '%s' "${resolved_prefix_paths[*]}")
fi

printf 'CrossRemoteDesktop %s 构建\n' "$platform_name"
printf '  源码目录: %s\n' "$project_root"
printf '  构建根目录: %s\n' "$build_root_path"
printf '  共享工程目录: %s\n' "$build_path"
printf '  构建配置: %s\n' "$configuration"
printf '  CMake 生成器: %s\n' "$generator"
if [[ -n "$prefix_path_value" ]]; then
    printf '  CMake 前缀: %s\n' "$prefix_path_value"
fi

prepare_arguments=(
    "-DUD_SOURCE_DIR=$project_root"
    "-DUD_BUILD_ROOT=$build_root_path"
    "-DUD_PLATFORM=$platform_directory"
    "-DUD_CONFIG=$configuration"
    "-DUD_REBUILD=$rebuild"
    "-DUD_SKIP_CONFIGURE=$skip_configure"
    -P "$project_root/cmake/PrepareBuildTree.cmake"
)
run_command "$cmake_command" "${prepare_arguments[@]}"

if [[ "$skip_configure" != true ]]; then
    configure_arguments=(
        -S "$project_root"
        -B "$build_path"
        -G "$generator"
        "-DUD_BUILD_ROOT=$build_root_path"
    )
    if [[ -n "$prefix_path_value" ]]; then
        configure_arguments+=("-DCMAKE_PREFIX_PATH=${prefix_path_value}")
    fi
    configure_arguments+=("${cmake_arguments[@]}")

    run_command "$cmake_command" "${configure_arguments[@]}"
elif [[ ! -f "${build_path}/CMakeCache.txt" ]]; then
    die "指定了 --skip-configure，但共享工程中不存在 CMakeCache.txt：${build_path}"
fi

if [[ "$configure_only" == true ]]; then
    printf '\nCMake 配置完成。\n'
    exit 0
fi

build_arguments=(
    --build "$build_path"
    --config "$configuration"
)
if [[ "$rebuild" == true ]]; then
    build_arguments+=(--clean-first)
fi
if ((${#targets[@]} > 0)); then
    build_arguments+=(--target "${targets[@]}")
fi
if ((jobs > 0)); then
    build_arguments+=(--parallel "$jobs")
fi

run_command "$cmake_command" "${build_arguments[@]}"

if [[ "$run_tests" == true ]]; then
    if ((${#targets[@]} > 0)); then
        printf '警告：指定 --target 时只构建所选目标；请确保筛选出的测试可执行文件已经构建。\n' >&2
    fi

    test_arguments=(
        -C "$configuration"
        --output-on-failure
        --no-tests=error
    )
    if ! is_blank "$test_label"; then
        test_arguments+=(-L "$test_label")
    fi
    if ! is_blank "$test_regex"; then
        test_arguments+=(-R "$test_regex")
    fi

    (
        cd -- "$build_path"
        run_command "$ctest_command" "${test_arguments[@]}"
    )
fi

if [[ "$platform_name" == 'macOS' ]]; then
    application_path="${output_directory}/UltraDesktop.app/Contents/MacOS/UltraDesktop"
else
    application_path="${output_directory}/UltraDesktop"
fi
built_application=false
if ((${#targets[@]} == 0)); then
    built_application=true
else
    for target in "${targets[@]}"; do
        if [[ "$target" == 'CrossRemoteDesktop' ]]; then
            built_application=true
            break
        fi
    done
fi

printf '\n构建成功。\n'
if [[ "$built_application" == true && -f "$application_path" ]]; then
    printf '  应用程序: %s\n' "$application_path"
fi
if [[ "$run_tests" == true ]]; then
    printf '  测试结果: 全部通过\n'
fi
