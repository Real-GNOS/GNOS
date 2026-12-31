#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""故意弄坏一处代码，确认某个测试因此变红。

    scripts/dev/sabotage.py <源文件> <用例文件> [--build "make ..."] [--anchors]

一个从来没有失败过的测试，还没有被证明它在测东西。这个工具把源文件里的一段
代码换成更弱的版本，再跑测试：

    - 测试变红  -> 这条语义确实有测试守着
    - 测试还绿  -> 没有测试覆盖它（NOT RED）
    - 编不过    -> 这个用例什么也没证明（nobuild）
    - 超时      -> 拿掉这个守卫会让测试挂死，挂死本身也是它存在的理由（HUNG）

用例文件是块结构，因为要替换的锚点经常跨好几行：

    ### 一句话说明守的是什么语义
    --- old
    要删掉的原文，逐字，包括缩进
    +++ new
    替换成什么，可以是空

## 两种模式

有 SABOTAGE_VERIFY 时，按用例逐个变异并跑它，例如：

    SABOTAGE_VERIFY='bash scripts/dev/verify.sh' \
        python3 scripts/dev/sabotage.py src/fs/core/vfs.c scripts/dev/cases/devpts.txt

没有 SABOTAGE_VERIFY 时只做锚点检查：确认每个 --- old 能在源文件里找到。
没装 QEMU 的机器上用这个，防止用例在代码改动后悄悄失效。

## 备份放在源文件旁边

不放 /tmp：用例运行到一半被 kill 时源文件停在变异态，而 /tmp 可能已经不在了，
那就没有东西可以恢复。
"""

import os
import shlex
import signal
import subprocess
import sys

DEFAULT_BUILD = "make -j4 CC=gcc build/GNOSKr.elf"
SHELL_OPS = ('&&', '||', '|', ';', '&')


def run_bounded(argv, timeout, cwd):
    """跑一条命令，超时就把整组进程杀掉。

    subprocess.run 的 timeout 只杀它自己起的那个进程，孙进程照跑。验证器往往是
    shell 脚本，里面再拉 QEMU；用例判 HUNG 之后 QEMU 还在占 CPU，后面每一个
    用例的基线测量都被拖慢，于是整体读起来像内核变慢了。
    """
    p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, cwd=cwd, start_new_session=True)
    try:
        out, _ = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        p.communicate()
        raise
    return p.returncode, out


def parse_cases(text):
    cases, label, old, new, mode = [], None, [], [], None
    for line in text.splitlines():
        if line.startswith('#') and not line.startswith('### '):
            # 注释可以出现在任何位置，包括最后一个用例之后。
            # 用例文件末尾常有一段"每个用例到底抓到过什么"的说明，那些行
            # 曾被塞进最后一个用例的替换文本，把散文替换进了 C 代码：编译
            # 失败，而带自定义验证器时编译失败算红，于是这个用例看起来在
            # 工作，实际什么都没测。
            continue
        if line.startswith('\\#'):
            # 锚点可能是 #define，不能缩进，写成 \#define 表示这是内容。
            line = line[1:]
        if line.startswith('### '):
            if label is not None:
                cases.append((label, '\n'.join(old), '\n'.join(new)))
            label, old, new, mode = line[4:].strip(), [], [], None
        elif line.strip() == '--- old':
            mode = 'old'
        elif line.strip() == '+++ new':
            mode = 'new'
        elif mode == 'old':
            old.append(line)
        elif mode == 'new':
            new.append(line)
    if label is not None:
        cases.append((label, '\n'.join(old), '\n'.join(new)))
    # 用例之间的空行不属于替换文本：替换进源码后大多无害，但落在一个多行
    # 宏中间就会把宏截断，用例根本编不过。
    return [(n, was, now.rstrip('\n')) for n, was, now in cases]


def split_verify(cmd):
    """把验证命令拆成 argv，不允许出现 shell 操作符。"""
    words = shlex.split(cmd)
    bad = [w for w in words if w in SHELL_OPS or w[:1] in '<>' or w[:2] == '2>']
    if bad:
        return None, ('SABOTAGE_VERIFY 不经过 shell，里面有 %s。把命令写进脚本。'
                      % ' '.join(bad))
    return words, None


def verify(words, build_words, cwd, timeout):
    """返回 (pass|red|hung|nobuild, 详情)。

    先构建，再验证。构建失败不等于测试变红——分不清这两者，就等于分不清
    "每个用例都红了"和"每个用例都在工作"。
    """
    if words is None:
        rc, out = run_bounded(build_words, timeout, cwd)
        if rc != 0:
            return 'nobuild', out
        return 'pass', out
    rc, out = run_bounded(words, timeout, cwd)
    if rc == 0:
        return 'pass', out
    if 'BUILD_FAILED' in out:
        return 'nobuild', out
    return 'red', out


def main():
    argv = sys.argv[1:]
    if len(argv) < 2:
        print(__doc__)
        return 2
    src, cases_path = argv[0], argv[1]
    build_cmd = DEFAULT_BUILD
    anchors_only = False
    i = 2
    while i < len(argv):
        if argv[i] == '--build' and i + 1 < len(argv):
            build_cmd = argv[i + 1]
            i += 2
            continue
        if argv[i] == '--anchors':
            anchors_only = True
            i += 1
            continue
        print('unknown argument: %s' % argv[i])
        return 2
    if not os.path.exists(src):
        print('no such source: %s' % src)
        return 2

    with open(cases_path, encoding='utf-8') as fh:
        cases = parse_cases(fh.read())
    if not cases:
        print('no cases parsed - check the ### / --- old / +++ new markers')
        return 2

    with open(src, encoding='utf-8') as fh:
        original = fh.read()

    build_words, err = split_verify(build_cmd)
    if err:
        print(err)
        return 2
    verify_cmd = os.environ.get('SABOTAGE_VERIFY')
    verify_words = None
    if verify_cmd:
        verify_words, err = split_verify(verify_cmd)
        if err:
            print(err)
            return 2
    else:
        print('SABOTAGE_VERIFY 未设置：只检查锚点，不构建、不跑测试。')

    weak = []
    if anchors_only or verify_words is None:
        for label, old, new in cases:
            if not old.strip():
                print('--- %s\n    空锚点，这个用例什么也不测' % label)
                weak.append(label)
            elif old not in original:
                print('--- %s\n    锚点没找到，这个用例什么也不测' % label)
                weak.append(label)
            else:
                print('--- %s\n    anchor ok' % label)
        print('锚点检查：%d 个用例，%d 个失效' % (len(cases), len(weak)))
        return 1 if weak else 0

    backup = src + '.sabotage-backup'
    # 备份已存在说明上一次跑到一半停了：源文件里是变异版，备份里是原文。
    # 继续跑会把变异版当成"原文"读进去，再把唯一一份好的覆盖掉。
    if os.path.exists(backup):
        print('REFUSED: %s 已存在，上一次运行停在用例应用中。' % backup)
        print('  比对：diff %s %s' % (backup, src))
        print('  恢复：cp %s %s && rm %s' % (backup, src, backup))
        return 2

    with open(backup, 'w', encoding='utf-8', newline='') as fh:
        fh.write(original)

    cwd = os.getcwd()
    try:
        for label, old, new in cases:
            print('--- %s' % label)
            if not old.strip():
                print('    空锚点，这个用例什么也不测')
                weak.append(label)
                continue
            if old not in original:
                print('    锚点没找到，这个用例什么也不测')
                weak.append(label)
                continue
            with open(src, 'w', encoding='utf-8', newline='') as fh:
                fh.write(original.replace(old, new, 1))
            try:
                verdict, detail = verify(verify_words, build_words, cwd, 480)
            except subprocess.TimeoutExpired:
                verdict, detail = 'hung', ''
            if verdict == 'red':
                for line in detail.splitlines()[:6]:
                    print('    ' + line)
            elif verdict == 'hung':
                print('    HUNG - 拿掉这个守卫后测试挂死而不是变红，'
                      '这本身就是它存在的理由')
            elif verdict == 'nobuild':
                print('    编译失败，这个用例什么也没证明')
                for line in detail.splitlines()[:6]:
                    print('      ' + line)
                weak.append(label)
            else:
                print('    NOT RED - 没有测试覆盖这条语义')
                weak.append(label)
            with open(src, 'w', encoding='utf-8', newline='') as fh:
                fh.write(original)
    finally:
        with open(src, 'w', encoding='utf-8', newline='') as fh:
            fh.write(original)
        os.remove(backup)

    try:
        verdict, _ = verify(None, build_words, cwd, 480)
        print('--- 恢复后基线：%s' % verdict)
    except subprocess.TimeoutExpired:
        print('--- 恢复后基线：hung')

    if weak:
        print('什么也没证明的用例：' + '、'.join(weak))
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
