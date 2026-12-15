#!/usr/bin/env bash
# 作业失败时，把构建与测试输出里的报错摘出来，发布成注解，并写进作业摘要。
#
# 作业日志要登录、有仓库权限才能读；注解不用：
#   GET /repos/<owner>/<repo>/check-runs/<job id>/annotations
# 匿名就能取到。一步最多 10 条 error 注解，所以摘录按大小切成至多 10 段，一段一条。
#
# 用法：report-failure.sh <构建与测试步骤 tee 出来的日志>
# 在 Linux 与 Windows（Git Bash）的 runner 上都要能跑：只用 bash、awk、tail。

set -u

log=${1:?usage: report-failure.sh <log file>}
maxChunks=10
chunkSize=3500

if [ ! -s "$log" ]; then
    echo "::error title=failure excerpt::no build or test output was captured in $log"
    exit 0
fi

# 摘录规则：
#   - 编译、链接、CMake 的报错行，各带后面 12 行（源码片段、MSVC 的 with [...] 块）；
#     MSVC 的 warning 行也算：/WX 下真正的原因在 warning 那一行。
#   - 模板实例化的上下文行。
#   - ctest 里没通过的用例的状态行，带它的输出，到下一个用例开始为止。
#   - ctest 末尾的失败清单。
# Ninja 的进度行（[3/128] Building ...）不收，上下文到它为止。
# 同一个头文件的报错会在每个翻译单元里重复一遍，相同的行只留第一次。
excerpt=$(awk '
    function emit(line,    key) {
        key = line
        sub(/ \[[^]]*\.vcxproj\]$/, "", key)
        if (length(key) >= 20) {
            if (key in seen) return
            seen[key] = 1
        }
        if (emitted >= 600) return
        print substr(line, 1, 500)
        ++emitted
    }
    { sub(/\r$/, "") }

    /^[[:space:]]*[0-9]+\/[0-9]+ Test +#[0-9]+:/ {
        context = 0
        if ($0 ~ /\*\*\*/) { emit($0); context = 80 }
        next
    }
    /^[[:space:]]*Start +[0-9]+: / { context = 0; next }
    /^\[[0-9]+\/[0-9]+\] / { context = 0; next }
    /tests failed out of|The following tests FAILED/ { emit($0); context = 60; next }

    /: (fatal )?error[: ]/ || /: warning [A-Z]+[0-9]+:/ || /^CMake Error/ ||
    /undefined reference to|multiple definition of|unresolved external symbol/ {
        emit($0)
        if (context < 12) context = 12
        next
    }
    /^FAILED: / || /: note: / || /: message : / || / required from / ||
    /In instantiation of / || /see reference to / || /see declaration of / {
        emit($0)
        next
    }
    context > 0 { emit($0); --context }
' "$log")

if [ -z "$excerpt" ]; then
    excerpt=$(tail -n 60 "$log" | awk '{ sub(/\r$/, ""); print substr($0, 1, 500) }')
fi

# 工作流命令里的消息是一行：百分号、回车、换行要转义。
publish() {
    local text=$1
    text=${text//'%'/%25}
    text=${text//$'\r'/%0D}
    text=${text//$'\n'/%0A}
    echo "::error title=failure excerpt part $2::$text"
}

chunk=
chunks=0
truncated=0
while IFS= read -r line; do
    if [ -n "$chunk" ] && [ $((${#chunk} + ${#line} + 1)) -gt "$chunkSize" ]; then
        chunks=$((chunks + 1))
        publish "$chunk" "$chunks"
        chunk=
        if [ "$chunks" -ge "$maxChunks" ]; then
            truncated=1
            break
        fi
    fi
    chunk+=$line$'\n'
done <<< "$excerpt"
if [ -n "$chunk" ] && [ "$truncated" -eq 0 ]; then
    chunks=$((chunks + 1))
    publish "$chunk" "$chunks"
fi

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
    {
        echo '### Failure excerpt'
        echo
        echo '```text'
        printf '%s\n' "$excerpt"
        echo '```'
    } >> "$GITHUB_STEP_SUMMARY"
fi

exit 0
