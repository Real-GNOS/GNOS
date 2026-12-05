#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
抖音作品下载器 (Douyin Video Downloader)
基于 Playwright 浏览器自动化，支持：
  - 从标准输入读取链接列表（纯链接 或 抖音分享文案均可）
  - 无头 / 有头模式切换、失败重试、随机延迟防检测、配置文件驱动、日志(终端+文件)
  - 默认伪装成 Windows 11 24H4 上的抖音 PC 客户端 8.7.0（不是已过时的 4.4.202）：
    版本链 douyin/8.7.0 -> Electron/36.4.0 -> Chrome/136.0.7103.149 ->
    Node/22.14.0；UA、UA-CH、JS 指纹三处版本由同一份 client_version 生成。
    注入 Electron 运行时全局变量（window.process.versions.electron / require /
    ipcRenderer / electron / DouyinBridge / TTElectron / __douyin_pc_client__），
    让页面 JS 判定为 PC 客户端而非普通浏览器。
    桌面视口 + navigator.platform=Win32 + UA-CH Windows/15.0.0 +
    zh-CN / Asia/Shanghai。抖音 PC 版无 Linux 版，Mac 版不常用，用 Linux/Mac
    指纹易被风控。UA 里的 Windows NT 10.0 是 Win10/Win11 共用内核版本，
    精确系统版本由 client_spoof.os_name 声明。
    升级版本用 --client-version 8.7.1 一键同步，或 --ua 覆盖整条 UA
  - 页面交互：抖音 PC 页会弹「登录后免费畅享高清视频」浮层，不点掉它
    播放器永远不触发真实视频请求。每轮刷新按 ESC -> 点关闭 X -> 点遮罩外
    -> 兜底 DOM 移除 关掉浮层，随后主动点击 <video> / 播放按钮并调 play()；
    Chromium 启动带 --autoplay-policy=no-user-gesture-required。
    真实作品流来自 douyinvod.com（如 v26-webf.douyinvod.com），命中即在合格
    候选里优先，且豁免「无 Content-Length + 长哈希」的噪声误杀。
  - 网络请求自动嗅探真实视频流：持续收集响应，但必须先等 <video> 元素
    刷出来且进入播放态才结算；刷不出来就继续等待/刷新（不丢元素创建前的请求）。
    跳过 effectcdn/byteeffecttos 特效素材、PC 站 UI 占位视频与长哈希噪声；
    小于 min_real_video_mb(默认 0.8MB) 的 mp4 视为异常，必须刷新；
    m3u8 播放列表一律拒绝；下载前还有一道硬闸复验，杜绝写出假 mp4；
    候选为空则自动刷新页面直到命中或达上限
  - 健壮解码：全程 errors='replace'，坏字节 -> U+FFFD，绝不抛 UnicodeDecodeError
  - 命名：标题不可解析 -> 「前 2 字 + aweme_id」；标题可读 -> 默认「标题 + aweme_id」
    （filename.append_id_to_normal_title=false 可改回纯标题）；id 缺失用链接哈希兜底
  - 链接支持：v.douyin.com 短链、www.douyin.com / www.iesdouyin.com 的
    video|note|share/video 长链、以及 /discover?modal_id=... /user/...?modal_id=...
    弹窗形态（自动规范化为 /video/<id>）；按出现顺序去重
  - 无参运行（或 -o -）：不打印帮助，等 stdin 输入链接，Ctrl+D 结束后把视频
    二进制流写 stdout；日志固定走 stderr / 日志文件，不污染数据流。只有 -h 显示帮助
  - stdout 是终端时立即拒绝，并指路「-f 强制 / -d DIR 或 -o PATH 下载到文件」
  - 多链接写 stdout 默认「拒绝」（实跑证实直接字节拼接会让 ffplay 从某处起一路报
    partial file、A-V 不同步），-f 才强制拼接；把 stdout_multi_links 设为
    "warn" 可改回放行并强警告；要逐段成文件请用 -d DIR
  - -o 只接受文件路径，指向目录直接报错并提示改用 -d；-o 与 -d 同时给会警告
  - -o PATH 传入多链接自动加序号(my_1.mp4 / my_2.mp4 ...)，不再互相覆盖
  - 落盘先写 .part 再原子 rename；m3u8/HLS 播放列表一律拒绝（避免文本写成假 .mp4）
  - 下载完整性闭环：强制 Range: bytes=0- 请求完整文件（不拿浏览器播放的
    206 分片），校验 Content-Length / Content-Range / 实际写入字节数；
    不完整则用 Range 续传补齐后复验；再按 MP4 box 结构逐个检查
    ftyp / moov|moof / mdat 是否有截断（对应 ffmpeg 刷屏的 partial file）。
    任何一项不过就删掉 .part 并报错，绝不把「能播一半」的坏文件交付。
  - 图文作品（photo/图集）：全程监听 image/* 响应，/note/ 或图集 DOM 判定后
    主动翻页触发懒加载，过滤头像/UI/二维码/小图并按响应顺序去重；逐张做
    魔数 + EOI/IEND/RIFF 完整性校验、已完整 SKIP、.part 原子落盘。
    可选 --merge-photos long|pdf|video 合并成长图/多页PDF/幻灯片MP4；
    stdout 单流语义下默认拒绝多图直拼，只有合并成单文件才输出
  - 图文/图集作品：短链 302 到 /note/ 作品页后，不触发播放（没有播放器），
    关登录浮层 + 翻页触发懒加载，每轮从 <img> 的 currentSrc||src 做 DOM 快照，
    三重过滤（含 douyinpic 固定图片 CDN / 排除 avatar / 排除 100x100 缩略图）、
    Set 去重，再复用噪声词表滤掉 douyinpic 上的 emoji/logo 站内素材；
    DOM 地址是前端 SDK 已签好名的成品 URL，直接 GET 即可，
    不用调 aweme/detail（那要 a_bogus 签名）。网络层 image/* 响应监听作为补充，
    DOM 优先合并；--no-dom-photos / --photo-domain / --photo-exclude 可调
  - 图文/图集（/note/）：不走视频嗅探，也不触发播放。spoofed_context_kwargs
    PC 指纹 + config.json 登录 Cookie 注入 -> 短链 302 -> SPA 渲染 -> 翻页触发
    懒加载 -> 页面内 JS 取 <img> 的 currentSrc||src -> douyinpic 且排除
    avatar/100x100 -> Set 去重（实测 16 张）-> 成品签名 URL 零 a_bogus 成本
    直接 GET；逐张魔数+结束标记校验、并发下载、可合并长图/PDF/幻灯片。
    默认 DOM-only：API 响应里的图片 URL 不是可直接 GET 的成品，只有 <img>
    currentSrc 是签好名的最终 CDN 地址；DOM 为空才回退网络层 response。
    --allow-network-photos 改回混合通道，--no-photos 关闭图文分支
  - stdin -> photo list（双向）：① 图片 CDN 成品直链清单可直接从 stdin 喂入
    （自动识别，--photo-urls 强制），跳过浏览器直接 GET（URL 已签名，零 a_bogus）；
    支持一行多 URL、分享文案内嵌、\0 分隔、# 多作品分组回读、--dry-run、
    --merge-photos 合并成单文件输出到 stdout。② 反向：--photo-list 从 stdin /
    位置参数读作品链接，只解析不下载，输出图集图片 URL 清单（plain/json/null，
    -o PATH 可写文件，多作品用 # 分组）。清单是纯文本，不受终端保护与多链接
    stdout reject 约束，也不写任何二进制到 stdout
  - 登录态：--login 打开有头浏览器，人工登录抖音后每 400ms 检测登录态 Cookie，
    命中后连续取样等签名稳定，立刻把最新全量 Cookie 原子写回 config.json
    （chmod 0600，日志只列名不列值）；后续每次 new_context 自动 add_cookies 注入。
    --clear-cookies 清除、--no-cookie-inject 临时跳过注入
  - 极速引擎 P0~P3：每线程 keep-alive 连接复用 + 302 直连地址缓存(TTL) +
    512KB 大块读；单文件多 Range 并发 + os.pwrite 按偏移写入预分配 .part；
    多 CDN 镜像先抽样比对 md5 再分流；写时累计覆盖区间、os.sendfile 直拷
    stdout、ffprobe 轻量探测。解析(playwright) / 下载(HTTP) 两级流水线。
    固定 1s 短延迟重试，不做指数退避；任一计划失败自动回退串行，
    完整性校验与 stdout 零字节承诺不变。--no-speed 一键全关
  - 总时长从播放器 DOM 读取（.xgplayer-time .time-duration，如 00:13），
    作为 --minutes 的权威下限：低于总时长自动提升到完整时长；--allow-clip
    才显式放行截短。指定 --minutes 后 ffmpeg 无损重封装，更新 moov 头 + 补结束
  - 已存在文件落盘前先做本地快速体检：完整 -> 直接 SKIP（不重复下载）；
    不完整 -> 从已有字节 Range 断点续传补齐后再校验；支持复用残留 .part
  - 落盘模式多线程并行下载（每个线程独立 playwright 实例）；固定短延迟重试，
    不做指数退避。stdout 流模式强制单线程，避免二进制交错
  - 命令行可直接给 1 个或多个 URL（引号包起来），支持省略 https:// 只写后面；
    给了位置参数就不再等待 stdin。--dry-run 只报告计划，不下载不写文件
  - stdout 模式绝不边下边写：默认缓冲到临时文件（可切内存缓冲），
    长度 + ftyp + 逐 MP4 box + 可选 ffprobe 全部通过后才一次性吐出；
    校验不过则 stdout 写出 0 字节并报错，绝不把半截文件交给下游。
  - 站点通用标题（如「在抖音记录美好生活」）不会被误当作品标题
  - 图集（图文作品）：DOM 快照 + 网络响应双通道收集、翻页触发懒加载、
    魔数/截断校验、并发原子落盘、已完整 SKIP；--merge-photos long|pdf|video
    可竖拼长图 / 多页PDF / 幻灯片MP4；stdout 只输出合并后的单文件。
    --no-photos 关闭图文支持
  - 合并自 dc.py 的 dc 子命令：download video|photo、user、follow、history、
    watchlater、favorite、collection、message、reserve、view。
    download photo 复用上面的图集引擎（不再用裸 urlopen）
  - 自动强制跟随重定向（默认开启）：浏览器层走完短链 302 -> 作品页 ->
    JS/meta refresh 跳转并等 URL 稳定；下载层对 CDN 302 到签名地址强制跟随，
    跨跳显式保留 UA/Referer、放宽跳数上限、HEAD 不降级、记录完整跳转链。
    配置 redirect 段，或用 --no-follow-redirects / --max-redirects 覆盖

注意: 为兼容抖音 CDN 部分节点不完整的证书链，HEAD 复核与下载均关闭了 TLS
证书校验(ssl.CERT_NONE)。若运行环境存在中间人风险，请自行改回严格校验。
m3u8 需自行用 ffmpeg 拉取：ffmpeg -i "<m3u8>" -c copy out.mp4

用法:
  # 默认（无参数）：等 stdin 输入链接，Ctrl+D 结束，视频流写 stdout
  python3 douyin_downloader.py > video.mp4
  echo "https://v.douyin.com/xxxx/" | python3 douyin_downloader.py > video.mp4
  echo "https://v.douyin.com/xxxx/" | python3 douyin_downloader.py | ffplay -
  # 查看参数说明 / 终端强制输出（屏幕会刷乱码）
  python3 douyin_downloader.py -h
  echo "https://v.douyin.com/xxxx/" | python3 douyin_downloader.py -f

  # 落盘（覆盖默认的 stdout 流）
  cat links.txt | python3 douyin_downloader.py -d ./out
  echo "https://v.douyin.com/xxxx/" | python3 douyin_downloader.py -o ./my.mp4
  cat links.txt | python3 douyin_downloader.py -o ./my.mp4   # 自动 my_1/my_2...

  # 图文作品：自动识别图集，逐张下载
  cat links.txt | python3 douyin_downloader.py -d ./out
  # 合并成竖拼长图 / 多页 PDF / 幻灯片 MP4
  cat links.txt | python3 douyin_downloader.py -d ./out --merge-photos long
  cat links.txt | python3 douyin_downloader.py -d ./out --merge-photos pdf
  cat links.txt | python3 douyin_downloader.py -d ./out --merge-photos video --photo-seconds 2
  # stdout 模式必须合并成单文件（多图直拼会得到不可读字节流）
  echo "https://v.douyin.com/xxxx/" | python3 douyin_downloader.py --merge-photos pdf > album.pdf
"""

import argparse
import concurrent.futures
from collections import OrderedDict
from datetime import datetime
import glob
import hashlib
import http.client
import io
import json
import queue
import stat
import threading
import logging
import os
import random
import re
import shutil
import ssl
import subprocess
import struct
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import List, Optional, Tuple
from urllib.parse import urljoin, urlparse, urlsplit

try:
    from playwright.sync_api import sync_playwright
except ImportError:
    print("缺少依赖 playwright，请先运行: pip install playwright && playwright install chromium", file=sys.stderr)
    sys.exit(1)


# 干扰链接默认关键词：effectcdn / byteeffecttos = 特效素材 CDN；
# douyinstatic / douyin-pc-web / uuu_ = PC 站 UI 占位视频（实测 0.19~0.22MB 的 video/mp4）。
NOISE_URL_KEYWORDS = ["effectcdn", "byteeffecttos", "ies.fe.effect",
                      "douyinstatic", "douyin-pc-web", "/uuu_"]

# 真实作品视频 CDN（用户实测：https://v26-webf.douyinvod.com/...）。
# 这类域名是「优先」而非「跳过」：命中即在合格候选里加权优先，且豁免
# 「响应头没给 Content-Length 时的长哈希噪声误杀」。
REAL_VIDEO_HOST_KEYWORDS = ["douyinvod.com", "douyinvod", "/aweme/v1/play", "video/tos"]

# 登录浮层（xc.txt 实测 DOM）：id 后缀随机，用前缀/属性选择器。
# 「登录后免费畅享高清视频」弹窗不关掉，播放器永远不触发真实视频请求。
LOGIN_OVERLAY_SELECTORS_DEFAULT = [
    '[id^="login-full-panel"]',
    "#login-panel-new",
    "#douyin-login-new-id",
    "#douyin_login_comp_flat_panel",
    '[data-bytereplay-mask="strict"]',
    '[class*="login-full-panel"]',
    '[class*="login-panel-new"]',
]
# 关闭按钮：header 右侧那个 X（xc.txt 里 .YoNA2Hyj.qKr0RhiL 包着 svg）；
# 混淆 class 会变，故多给几种兜底。
LOGIN_CLOSE_SELECTORS_DEFAULT = [
    '#douyin_login_comp_flat_panel_header > div:last-child',
    '[id^="login-full-panel"] [aria-label*="关闭"]',
    '[id^="login-full-panel"] [aria-label*="close" i]',
    '[id^="login-full-panel"] [class*="close" i]',
    '[class*="login"] [class*="close" i]',
    '[id^="login-full-panel"] svg',
]
# 播放触发目标：先点 video，再点播放器容器/播放按钮，最后调 play()
PLAY_TRIGGER_SELECTORS_DEFAULT = [
    "video",
    "xg-video video",
    '[class*="xgplayer"] video',
    '[class*="player"] video',
    '[class*="play-btn" i]',
    '[class*="play-button" i]',
    '[aria-label*="播放"]',
    '[aria-label*="play" i]',
]

# 下载完整性：抖音 PC 页用 MSE/Range 播放时，douyinvod.com 常只返回
# 206 Partial Content 的一个 fragment。旧逻辑读到 EOF 就 rename，产出
# 「能播 56%、后面全是 partial file」的半截 mp4。这里全部堵住。
# ----------------------------- 登录态 Cookie -----------------------------
# 登录成功后，Playwright context.cookies() 的全部 Cookie 会写进 config.json
# 的 "cookies" 数组；后续每次 new_context 时自动 add_cookies 注入。
# Cookie 是账号凭据：配置文件会被 chmod 0600，日志只列名不列值。
COOKIE_DEFAULTS = {
    "auto_inject": True,               # 每次运行自动注入 config 里的 cookies
    "filter_expired": True,           # 注入前剔除已过期 Cookie
    "keep_session_cookies": True,     # expires=-1 的会话 Cookie 保留
    "log_names_only": True,           # 日志只打 Cookie 名，绝不打值
    "file_mode": 0o600,               # 写回 config.json 后的权限
    # 不把登录 Cookie 发给第三方 CDN 域名（签名 URL 自带鉴权，外发反而有隐私/风控风险）
    "inject_to_download": False,
    "login_page": "https://www.douyin.com/",
    "login_wait_timeout_sec": 300,    # 等人工登录的最长时间
    "login_poll_ms": 400,             # 「迅速」：每 400ms 检测一次登录态
    "login_stable_checks": 3,         # 命中后连取 3 次签名不变才写，确保拿到最新值
    "login_stable_interval_ms": 400,
    "trigger_login_button": True,     # best-effort 点一下登录按钮弹窗
    "reuse_existing_login": True,     # config 里确为登录态时才注入，允许秒退
    "require_login_before_save": True,  # 落盘前复核，拒绝写入游客 Cookie
    "login_confirm_checks": 2,        # 命中后连续确认仍为登录态，防瞬时误判
}

# ---- 登录态判定表（实测修正）----
# 游客一打开抖音就会下发这一批设备/风控 Cookie，绝不能单独当登录态：
#   odin_tt / UIFID / UIFID_TEMP / ttwid / s_v_web_id / passport_csrf_token /
#   web_sign_token / x-web-secsdk-uid / d_ticket / n_mh / ...
# 之前把 odin_tt 放进强名单，导致未登录也秒判「已登录」并写回游客 Cookie。
GUEST_COOKIE_NAMES = {
    "odin_tt", "UIFID", "UIFID_TEMP", "ttwid", "s_v_web_id",
    "passport_csrf_token", "passport_csrf_token_default", "web_sign_token",
    "x-web-secsdk-uid", "d_ticket", "n_mh", "store-region-src",
    "passport_assist_user", "passport_auth_status", "sso_uid_tt",
    "toutiao_sso_user", "biz_trace_id", "fpk1", "fpk2", "strategyABtestKey",
    "IsDouyinActive", "enter_pc_once", "home_can_add_dy_2_desktop",
    "architecture", "device_web_cpu_core", "device_web_memory_size",
    "dy_sheight", "dy_swidth", "is_support_rtm_web_ts",
    "bd_ticket_guard_core_version", "stream_recommend_feed_params",
}

# 只有登录成功后才会下发的会话 Cookie（单独出现即可判定）。
# sid_tt 是登录会话票据：实测游客态那 24 条 Cookie 名单里没有它，而 PC 端
# 部分登录方式不下发 sessionid、只给 sid_tt(+uid_tt)，漏掉它会把真实登录态
# 误判成游客、导致 Cookie 不注入。
STRONG_LOGIN_COOKIES = {"sessionid", "sessionid_ss", "sid_tt"}
# 组合兜底：某些登录方式下 sid_guard 与 uid_tt 同时出现才算
LOGIN_PAIR_A = {"sid_guard"}
LOGIN_PAIR_B = {"uid_tt", "uid_tt_ss"}
# 仅供诊断展示的「相关名字」全集
LOGIN_COOKIE_NAMES = (STRONG_LOGIN_COOKIES | LOGIN_PAIR_A | LOGIN_PAIR_B
                      | {"sid_tt"})

COOKIE_ALLOWED_KEYS = {
    "name", "value", "domain", "path", "expires",
    "httpOnly", "secure", "sameSite", "url",
}


# ----------------------------- 图文作品（photo） -----------------------------
# 抖音「图文/图集」作品没有 <video>，只有一组轮播大图。旧版会傻等 8 轮视频元素
# 然后失败。这里在网络层收集 image/* 响应，主动翻页触发懒加载，逐张校验下载。
PHOTO_DEFAULTS = {
    "enabled": True,                 # 总开关；关掉则完全回到「只下视频」
    "min_photo_kb": 20,              # 小于此体积的视为头像/图标/占位图
    "max_photos": 50,                # 实测图集有 16 张，留足容量（原 30）
    "carousel_steps": 24,            # 每页约 1~2 张，16 张需 ≥16 轮（原 12）
    "carousel_wait_ms": 400,         # 每翻一页等图片请求的时间（原 500ms）
    "carousel_no_growth_stop": 3,    # 连续 N 次无新增图片就停
    "merge": "none",                 # none=逐张保存 | long=竖拼长图 | pdf=多页PDF | video=幻灯片mp4
    "merge_long_width": 0,           # 0=按最宽的一张；>0 统一缩放到该宽度
    "merge_video_seconds": 3.0,      # video 模式每张停留秒数
    "merge_video_fps": 25,
    "merge_video_width": 1280,
    "merge_video_height": 720,
    "keep_individual": True,         # 合并后是否保留逐张原图
    "parallel": 4,                   # 逐张下载的并发数
    "verify": True,                  # 魔数 + 结束标记完整性校验
    "reject_html": True,             # 拒绝 HTML 错误页伪装成图片
    "stdout_requires_merge": True,   # stdout 单流语义：只允许合并后的单文件输出
    # ---- DOM 收集通道（网页端接口要 a_bogus 签名，DOM 里的 <img> 已是签好名的成品 URL）----
    "dom_collect": True,             # 从 document.querySelectorAll('img') 直接取 URL
    "dom_include": ["douyinpic"],    # 三重过滤之一：抖音图片 CDN 固定域名
    "dom_exclude": ["avatar", "100x100"],  # 之二/之三：头像、缩略图占位
    "dom_extra_include": [],         # 可选追加域名（如 byteimg / tos-cn）
    "dom_priority": True,            # DOM 地址优先于网络层响应地址（成品签名 URL）
    "dom_snapshot_each_step": True,  # 每翻一页都做 DOM 快照，避免漏掉翻过的轮播图
    "dom_final_snapshot": True,      # 翻页结束后再补一次
    "dom_allow_network_fallback": True,  # DOM 为空时仍用 response 监听兜底
    # 三重过滤之外再复用现有噪声词表（emoji/logo/icon/effectcdn/...）。
    # 现实里 p3-pc-sign.douyinpic.com 也可能挂表情/站内素材，纯靠 douyinpic
    # 域名判不出；这层只在 Python 侧按 URL 关键词过滤，不对体积误杀。
    "dom_extra_noise_filter": True,
    # 网页端 aweme/detail 要 a_bogus 签名，API 响应里的图片 URL 不是可直接 GET
    # 的成品；只有 SPA 渲染后 <img> 的 currentSrc 是前端 SDK 签好名的最终 CDN
    # 地址。默认严格只用 DOM 通道，DOM 为空时才自动回退网络层 response。
    "dom_only": True,                # --allow-network-photos 可改回混合通道
}

PHOTO_MIME = re.compile(r"image/(jpe?g|png|webp|heic|heif|avif|gif)", re.I)
PHOTO_EXT = re.compile(r"\.(jpe?g|png|webp|heic|heif|avif|gif)(\?|$)", re.I)
# 真实作品图片 CDN（p3/p6-pc-sign.douyinpic.com、byteimg、tos-cn、pgc-image 等）
PHOTO_CDN_KEYWORDS = [
    "douyinpic", "byteimg", "bytecdn", "tos-cn", "pgc-image",
    "image", "photo", "/img/", "origin", "aweme/snssdk",
]
# 头像 / UI / 特效 / 二维码 / 占位图：一律不进图集
PHOTO_NOISE_KEYWORDS = [
    "avatar", "emoji", "logo", "icon", "qrcode", "sprite", "placeholder",
    "effectcdn", "byteeffecttos", "ies.fe.effect", "douyinstatic",
    "douyin-pc-web", "/uuu_", "1x1", "blank", "loading", ".svg",
    "default_avatar", "head_", "cover_default", "bg_", "background",
    "share_", "watermark", "badge", "thumb_", "tiny_", "empty",
    "100x100", "100_100", "avatar_",
]
PHOTO_NEXT_SELECTORS = [
    '[class*="swiper-button-next" i]', '[class*="arrow-right" i]',
    '[class*="next-btn" i]', '[class*="slide-next" i]',
    '[aria-label*="下一张"]', '[aria-label*="next" i]',
    '[class*="xgplayer"] [class*="next" i]',
]


SPEED_DEFAULTS = {
    # ---- P0：连接复用 / 大块读 / 关掉链接间延迟 ----
    "enabled": True,                 # 总开关；关掉则完全回到串行单连接
    "chunk_size_kb": 512,            # 串行路径单次 read（原 64KB）
    "keep_alive": True,              # 每工作线程复用一条 HTTP(S) 连接
    "final_url_cache_sec": 300,      # 缓存 302 后的 CDN 直连地址（签名有时效）
    "no_inter_link_delay": True,     # 极速模式：关闭链接间随机防检测延迟
    "pipeline_resolve": True,        # 解析(playwright) / 下载(HTTP) 两级流水线
    "resolver_workers": 2,           # 解析线程池大小
    # ---- P1：单文件多 Range 并发 ----
    "parallel_ranges": 6,            # 单个文件并发块数
    "max_parallel_ranges": 12,       # 线性自适应的硬上限
    "min_parallel_size_mb": 0.05,    # 小于此体积不值得切块
    "min_part_mb": 1,                # 每块至少 1MB，避免碎块
    "range_timeout_sec": 60,
    "linear_adapt": True,            # 线性 +1/-1，不是指数退避
    # ---- P2：多 CDN 域名分流 ----
    "multi_cdn": True,
    "cdn_sample_bytes": 4096,        # 抽样比对前 4KB 的 md5，确认是同一文件
    # ---- P3：削掉校验 / 输出 I/O ----
    "track_coverage": True,          # 边写边累计已覆盖区间，无空洞才交付
    "ffprobe_light": True,           # 轻量探测（不数全包），box 全量扫描仍保留
    "sendfile_stdout": True,         # Linux os.sendfile 直拷，省一次用户态拷贝
}


DOWNLOAD_DEFAULTS = {
    "verify_integrity": True,        # 总开关：不合格绝不 rename / 吐流
    # 首次请求显式 Range: bytes=0-，避免命中浏览器播放时缓存的 206 分片
    "force_full_range": True,
    # 206 分片必须按 Range 续传补齐到 Content-Range 的 total
    "range_resume": True,
    "reject_partial_206": True,
    "max_resume_attempts": 32,       # 单次下载最多续传几段
    "max_resume_parts": 32,          # 兼容旧字段名
    "timeout_sec": 60,
    "read_timeout_sec": 60,          # 兼容旧字段名
    "chunk_size_kb": 64,
    "check_mp4_boxes": True,         # 逐 box 检查 ftyp / moov|moof / 尾部截断
    "require_moov_or_moof": True,
    "require_ftyp": True,
    # 无 Content-Length(chunked) 时，用嗅探阶段得到的总长做交叉校验
    "cross_check_sniff_size": True,
    # stdout 模式：先落临时文件完整校验，再一次性写出（保证不吐坏流）
    "verify_before_stdout": True,
    # 校验通过后用 ffmpeg 把 moov 挪到文件头（可选，环境无 ffmpeg 自动跳过）
    "ffmpeg_faststart": False,
    "log_range_progress": True,
    # 末尾残留不足一个 box 头的字节也视为截断（CDN 半途断连常见）
    "strict_tail_bytes": True,
    # 有 ffprobe 时再做一次容器级校验，能抓出 box 扫描看不出的内部截断；
    # 未安装则自动跳过，仅靠上面的 MP4 box 结构校验，不引入硬依赖
    "ffprobe_verify": True,
    # ---- 已存在文件：快速校验 / 跳过 / 断点续传 ----
    "skip_complete_files": True,
    "resume_partial_files": True,
    "reuse_part_file": True,
    # ---- 并行 ----
    "max_workers": 4,
    "fixed_retry_delay_sec": 1.0,
    # ---- 时长 / 片段 ----
    "duration_floor_to_video": True,
    "remux_after_clip": True,
}

INTERACTION_DEFAULT = {
    # 必须先关掉登录弹窗，否则视频永远不播放
    "dismiss_login_overlay": True,
    "login_overlay_selectors": list(LOGIN_OVERLAY_SELECTORS_DEFAULT),
    "login_close_selectors": list(LOGIN_CLOSE_SELECTORS_DEFAULT),
    "fallback_remove_overlay": True,   # 点不到就直接从 DOM 移除
    "send_escape": True,               # 先试 ESC
    "max_dismiss_retries": 3,          # SPA 可能重新弹出，每轮多试几次
    "click_to_play": True,
    "play_selectors": list(PLAY_TRIGGER_SELECTORS_DEFAULT),
    "autoplay_policy_arg": True,       # Chromium 启动参数，绕过用户手势限制
    "mute_audio": True,
    "require_playing": True,           # 必须真正开始播放才算就绪
    "post_click_wait_ms": 1200,        # 点完等请求打出来
    "prefer_real_cdn_hosts": list(REAL_VIDEO_HOST_KEYWORDS),
}

# ---------------------------------------------------------------------------
# 客户端伪装：抖音 PC 客户端 (awemePcClient) for Windows。
# 抖音 PC 版没有 Linux 版，Mac 版不常用；用 Linux/Mac 指纹容易被风控标记。
# 旧版 4.4.202 的 UA 是 2022 年的（Chrome/104 + Electron/20），早已过期，
# 平台可能判定为过时客户端直接拒绝服务，故整体升级到当前 8.7.0 版本链。
#
# 8.7.0 版本链（保持 UA / UA-CH / JS 指纹三者版本一致，否则自相矛盾更假）：
#   抖音 PC 8.7.0 (Windows, 2026)  ->  Electron 36.4.0
#   Electron 36.4.0                ->  Chromium 136.0.7103.149 / Node 22.14.0 / V8 13.6
# 依据：Electron 36.0.0 升级 Chromium 136.0.7103.48 + Node 22.14.0 + V8 13.6；
#       Electron 36.4.0 把 Chromium 升到 136.0.7103.149。
#
# 注意：UA 里的 "Windows NT 10.0" 是 Win10/Win11 共用内核版本号，不能改，
# 精确的「Windows 11 24H4」通过 client_spoof 段的操作系统字段与指纹补齐。
# ---------------------------------------------------------------------------
PC_VERSION_DEFAULT = {
    "douyin": "8.7.0",
    "aweme_pc_client": "8.7.0",
    "electron": "36.4.0",
    "chrome": "136.0.7103.149",
    "node": "22.14.0",
    "v8": "13.6",
    # 以下两项是 UA 结构占位，不是 8.7.0 Windows 客户端的实测抓包值。
    # 若手上抓到了真实值，改 config.json 的 client_version.build_id /
    # release_tag，或直接用 --ua 覆盖整条 UA。
    "build_id": "12034427",
    "release_tag": "tt.4.release.douyin.195",
}

# Electron 运行时全局变量注入开关（用户要求：让页面更确信这是 PC 客户端）
ELECTRON_INJECT_DEFAULT = {
    "enabled": True,
    "window_process": True,      # window.process / process.versions.electron|chrome|node|v8
    "window_require": True,      # window.require('electron')
    "ipc_renderer": True,        # ipcRenderer / electronAPI
    "jsbridge": True,            # DouyinBridge / douyin / aweme / __douyin_pc_client__
    "electron_api": True,        # window.electron / __electron / TTElectron / chrome
    "extra_globals": {},         # 自定义 window.xxx = value
}

CLIENT_SPOOF_DEFAULT = {
    # 操作系统必须填：Windows 11 24H4（按用户指定）
    "os_name": "Windows 11 24H4",
    "platform": "Win32",             # navigator.platform
    "ua_platform": "Windows",        # navigator.userAgentData.platform / sec-ch-ua-platform
    "ua_platform_version": "15.0.0", # Win11 的 UA-CH platformVersion
    "viewport": {"width": 1440, "height": 900},
    "is_mobile": False,              # PC 客户端，必须是桌面上下文
    "has_touch": False,
    "device_scale_factor": 1,
    "locale": "zh-CN",
    "timezone_id": "Asia/Shanghai",
    "client_version": dict(PC_VERSION_DEFAULT),
    "electron_inject": dict(ELECTRON_INJECT_DEFAULT),
    "force_navigator": True,         # 用 init_script 补齐 navigator 指纹
}


def chrome_major(chrome_version: str) -> str:
    return str(chrome_version or "").split(".")[0] or "136"


def build_pc_ua(spoof: dict) -> str:
    """按版本链拼装 PC 客户端 UA，保证各处版本号来自同一份配置。"""
    v = spoof.get("client_version", PC_VERSION_DEFAULT)
    tag = v.get("release_tag", "")
    e = f"Electron/{v['electron']}" + (f"-{tag}" if tag else "")
    tt = f"TTElectron/{v['electron']}" + (f"-{tag}" if tag else "")
    return (
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        f"(KHTML, like Gecko) douyin/{v['douyin']} Chrome/{v['chrome']} "
        f"{e} {tt} Safari/537.36 "
        f"awemePcClient/{v['aweme_pc_client']} buildId/{v['build_id']} osName/Windows"
    )


def build_client_hints(spoof: dict) -> dict:
    """按版本链生成 UA Client Hints，避免「UA 说 136、CH 说 104」自相矛盾。"""
    v = spoof.get("client_version", PC_VERSION_DEFAULT)
    major, full = chrome_major(v["chrome"]), v["chrome"]
    return {
        "sec-ch-ua": f'"Chromium";v="{major}", "Not A;Brand";v="99", "Google Chrome";v="{major}"',
        "sec-ch-ua-mobile": "?0",
        "sec-ch-ua-platform": f'"{spoof.get("ua_platform", "Windows")}"',
        "sec-ch-ua-platform-version": f'"{spoof.get("ua_platform_version", "15.0.0")}"',
        "sec-ch-ua-full-version-list":
            f'"Chromium";v="{full}", "Not A;Brand";v="99.0.0.0", "Google Chrome";v="{full}"',
    }


DOUYIN_PC_UA = build_pc_ua(CLIENT_SPOOF_DEFAULT)
CLIENT_HINTS_DEFAULT = build_client_hints(CLIENT_SPOOF_DEFAULT)


def spoof_cfg(cfg: Optional[dict]) -> dict:
    """取出并补全伪装配置；版本/CH/注入开关都做二级合并，避免只写一项就丢默认。"""
    s = dict(CLIENT_SPOOF_DEFAULT)
    s["viewport"] = dict(CLIENT_SPOOF_DEFAULT["viewport"])
    s["client_version"] = dict(PC_VERSION_DEFAULT)
    s["electron_inject"] = dict(ELECTRON_INJECT_DEFAULT)
    s["electron_inject"]["extra_globals"] = {}
    user_hints = {}
    if isinstance(cfg, dict) and isinstance(cfg.get("client_spoof"), dict):
        extra = cfg["client_spoof"]
        for k, v in extra.items():
            if k == "client_hints" and isinstance(v, dict):
                user_hints = v
            elif k == "viewport" and isinstance(v, dict):
                s["viewport"].update(v)
            elif k == "client_version" and isinstance(v, dict):
                s["client_version"].update(v)
            elif k == "electron_inject" and isinstance(v, dict):
                s["electron_inject"].update(v)
                if isinstance(v.get("extra_globals"), dict):
                    s["electron_inject"]["extra_globals"] = dict(v["extra_globals"])
            else:
                s[k] = v
    # CH 基于当前版本链生成，用户显式项最后覆盖
    s["client_hints"] = build_client_hints(s)
    s["client_hints"].update(user_hints)
    return s


def effective_ua(cfg: Optional[dict] = None) -> str:
    """显式 user_agent 优先；为空则按版本链自动拼装。"""
    ua = (cfg.get("user_agent") if isinstance(cfg, dict) else None)
    return ua or build_pc_ua(spoof_cfg(cfg))


def build_request_headers(cfg: Optional[dict] = None,
                          extra: Optional[dict] = None) -> dict:
    """下载 / HEAD 复核统一请求头：PC 客户端 UA + 一致的 Client Hints。"""
    s = spoof_cfg(cfg)
    h = {
        "User-Agent": effective_ua(cfg),
        "Referer": "https://www.douyin.com/",
        "Accept": "*/*",
        "Accept-Language": "zh-CN,zh;q=0.9",
    }
    h.update(s["client_hints"])
    if extra:
        h.update(extra)
    return h


def check_version_consistency(cfg: dict, logger: logging.Logger) -> None:
    """自检 UA 与版本链是否自洽；不一致往往是只改了一处导致的风控破绽。"""
    s = spoof_cfg(cfg)
    v, ua = s["client_version"], effective_ua(cfg)
    bad = []
    for label, frag in (
        ("客户端", f"douyin/{v['douyin']}"),
        ("awemePcClient", f"awemePcClient/{v['aweme_pc_client']}"),
        ("Chrome", f"Chrome/{v['chrome']}"),
        ("Electron", f"Electron/{v['electron']}"),
    ):
        if frag not in ua:
            bad.append(f"{label} 应为 {frag}")
    if "Electron/" not in ua or "awemePcClient" not in ua:
        bad.append("UA 缺少 PC 客户端/Electron 标识")
    if "Linux" in ua or "Macintosh" in ua:
        bad.append("UA 含 Linux/Mac 指纹（抖音 PC 版无 Linux 版）")
    for legacy in ("4.4.202", "Chrome/104", "Electron/20.1.0"):
        if legacy in ua:
            bad.append(f"UA 仍含已过时的 {legacy}")
    if "windows" not in str(s["ua_platform"]).lower() or s["platform"] != "Win32":
        bad.append("操作系统指纹不是 Windows")
    if bad:
        logger.warning("伪装版本链不一致，可能触发风控：" + "；".join(bad)
                       + "。建议用 --client-version 一键同步，或 --ua 覆盖整条 UA")
    else:
        logger.info(f"[伪装] 版本链自洽：douyin/{v['douyin']} "
                    f"Electron/{v['electron']} Chrome/{v['chrome']} "
                    f"Node/{v['node']} | {s['os_name']}")


def build_client_init_script(cfg: Optional[dict] = None) -> str:
    """
    注入到每个页面：补齐 Windows 11 的 navigator 指纹，并注入 Electron
    运行时特有的全局变量（window.process / require / ipcRenderer /
    DouyinBridge 等），让页面 JS 判定这是抖音 PC 客户端而不是普通浏览器。
    """
    s = spoof_cfg(cfg)
    v, inj = s["client_version"], s["electron_inject"]
    payload = {
        "ua": effective_ua(cfg),
        "osName": s["os_name"],
        "platform": s["platform"],
        "uaPlatform": s["ua_platform"],
        "platformVersion": s["ua_platform_version"],
        "uaFullVersion": v["chrome"],
        "chromeMajor": chrome_major(v["chrome"]),
        "mobile": bool(s["is_mobile"]),
        "v": v,
        "inj": {
            "enabled": bool(inj.get("enabled", True)),
            "window_process": bool(inj.get("window_process", True)),
            "window_require": bool(inj.get("window_require", True)),
            "ipc_renderer": bool(inj.get("ipc_renderer", True)),
            "jsbridge": bool(inj.get("jsbridge", True)),
            "electron_api": bool(inj.get("electron_api", True)),
            "extra_globals": inj.get("extra_globals", {}) or {},
        },
    }
    js = r"""
(() => {
  const S = __DOUYIN_SPOOF_JSON__;
  const V = S.v, I = S.inj;
  const def = (obj, key, getter) => {
    try { Object.defineProperty(obj, key,
        {get: getter, configurable: true, enumerable: true}); } catch (e) {}
  };

  // ---- navigator / UA-CH：Windows 11 桌面指纹 ----
  def(Navigator.prototype, 'userAgent', () => S.ua);
  def(Navigator.prototype, 'platform', () => S.platform);
  def(Navigator.prototype, 'appVersion', () => S.ua);
  const brands = [
    {brand: 'Chromium', version: S.chromeMajor},
    {brand: 'Not A;Brand', version: '99'},
    {brand: 'Google Chrome', version: S.chromeMajor}
  ];
  const fullVersionList = [
    {brand: 'Chromium', version: S.uaFullVersion},
    {brand: 'Not A;Brand', version: '99.0.0.0'},
    {brand: 'Google Chrome', version: S.uaFullVersion}
  ];
  const uad = {
    brands: brands, mobile: S.mobile, platform: S.uaPlatform,
    platformVersion: S.platformVersion, uaFullVersion: S.uaFullVersion,
    architecture: 'x86', bitness: '64', model: '', wow64: false,
    fullVersionList: fullVersionList,
    getHighEntropyValues: () => Promise.resolve({
      brands: brands, fullVersionList: fullVersionList, mobile: S.mobile,
      platform: S.uaPlatform, platformVersion: S.platformVersion,
      uaFullVersion: S.uaFullVersion,
      architecture: 'x86', bitness: '64', model: '', wow64: false
    })
  };
  def(Navigator.prototype, 'userAgentData', () => uad);
  def(window, '__douyinClientOsName', () => S.osName);

  // ---- Electron 运行时特有变量 ----
  if (I.enabled) {
    const versions = {
      electron: V.electron, chrome: V.chrome, node: V.node, v8: V.v8,
      uv: '1.50.1', zlib: '1.3.1', openssl: '3.0.16',
      ares: '1.34.5', http_parser: '2.9.4', modules: '127', nghttp2: '1.61.0',
      unicode: '15.1', napi: '10', llhttp: '9.2.1',
      icu: '76.1', cldr: '46.0', tz: '2024b'
    };
    const proc = {
      platform: 'win32', arch: 'x64', type: 'renderer',
      versions: versions, version: V.electron,
      isRenderer: true, isMainFrame: true,
      execPath: 'C:\\Program Files\\Douyin\\douyin.exe',
      resourcesPath: 'C:\\Program Files\\Douyin\\resources',
      env: {OS: 'Windows_NT', USERPROFILE: 'C:\\Users\\User',
            APPDATA: 'C:\\Users\\User\\AppData\\Roaming',
            PROCESSOR_ARCHITECTURE: 'AMD64'},
      cwd: () => 'C:\\Program Files\\Douyin',
      hrtime: () => [0, 0],
      on: () => {}, once: () => {}, off: () => {},
      nextTick: (fn) => Promise.resolve().then(fn)
    };

    const ipcRenderer = {
      send: () => {}, sendSync: () => undefined, sendTo: () => {},
      sendToHost: () => {}, postMessage: () => {},
      on: () => ipcRenderer, once: () => ipcRenderer,
      addListener: () => ipcRenderer, removeListener: () => ipcRenderer,
      removeAllListeners: () => ipcRenderer,
      invoke: () => Promise.resolve({}),
      eventNames: () => []
    };
    const electronModule = {
      ipcRenderer: ipcRenderer,
      contextBridge: {exposeInMainWorld: () => {}},
      shell: {openExternal: () => Promise.resolve(), openPath: () => Promise.resolve(''),
              showItemInFolder: () => {}, beep: () => {}},
      clipboard: {readText: () => '', writeText: () => {}},
      webFrame: {setZoomFactor: () => {}, getZoomFactor: () => 1,
                 setZoomLevel: () => {}, insertText: () => {}},
      webUtils: {getPathForFile: () => ''},
      nativeImage: {createEmpty: () => ({})},
      remote: undefined
    };
    const req = (name) => {
      if (name === 'electron') return electronModule;
      return {};   // 宽容 stub，避免页面 require 其它模块时抛异常
    };
    req.resolve = () => '';
    req.cache = {};
    req.main = undefined;

    const bridge = {
      platform: 'win32', osName: S.osName, isPC: true, isElectron: true,
      appVersion: V.douyin, clientVersion: V.douyin,
      electronVersion: V.electron, chromeVersion: V.chrome,
      invoke: () => Promise.resolve({}), call: () => Promise.resolve({}),
      send: () => {}, on: () => {}, off: () => {},
      getAppInfo: () => Promise.resolve({
        version: V.douyin, platform: 'win32', osName: S.osName,
        electron: V.electron, chrome: V.chrome
      })
    };
    const ttElectron = {version: V.electron, release: V.release_tag,
                        platform: 'win32', isTTElectron: true};

    if (I.window_process) def(window, 'process', () => proc);
    if (I.window_require) def(window, 'require', () => req);
    if (I.ipc_renderer) {
      def(window, 'ipcRenderer', () => ipcRenderer);
      def(window, 'electronAPI', () => bridge);
    }
    if (I.jsbridge) {
      def(window, 'DouyinBridge', () => bridge);
      def(window, 'douyin', () => bridge);
      def(window, 'aweme', () => bridge);
      def(window, '__douyin_pc_client__', () => ({
        version: V.douyin, platform: 'win32', osName: S.osName,
        electron: V.electron, isPC: true
      }));
    }
    if (I.electron_api) {
      def(window, 'electron', () => electronModule);
      def(window, '__electron', () => electronModule);
      def(window, 'TTElectron', () => ttElectron);
      def(window, '__tt_electron__', () => ttElectron);
      def(window, 'chrome', () => ({
        runtime: {id: undefined, lastError: undefined,
                  sendMessage: () => {}, onMessage: {addListener: () => {}}},
        loadTimes: () => ({}), csi: () => ({}), app: {isInstalled: false}
      }));
    }
    const extra = I.extra_globals || {};
    Object.keys(extra).forEach((k) => {
      try { def(window, k, () => extra[k]); } catch (e) {}
    });
    try {
      document.documentElement.setAttribute('data-client', 'awemePcClient');
      document.documentElement.setAttribute('data-platform', 'win32');
      document.documentElement.setAttribute('data-app-version', V.douyin);
    } catch (e) {}
  }
})();
"""
    return js.replace("__DOUYIN_SPOOF_JSON__",
                      json.dumps(payload, ensure_ascii=False))


# ----------------------------- 配置加载 -----------------------------

def load_config(path: str) -> dict:
    default = {
        "headless": True,
        "download_dir": "./downloads",
        "timeout_ms": 30000,
        "navigation_timeout_ms": 60000,
        "retry": 3,
        "retry_delay_sec": 2,
        "min_delay_sec": 1.5,
        "max_delay_sec": 4.0,
        "user_agent": DOUYIN_PC_UA,
        # 客户端操作系统 + 版本链 + Electron 运行时指纹：必须 Windows
        "client_spoof": {
            "os_name": "Windows 11 24H4",
            "platform": "Win32",
            "ua_platform": "Windows",
            "ua_platform_version": "15.0.0",
            "viewport": {"width": 1440, "height": 900},
            "is_mobile": False,
            "has_touch": False,
            "device_scale_factor": 1,
            "locale": "zh-CN",
            "timezone_id": "Asia/Shanghai",
            "client_version": dict(PC_VERSION_DEFAULT),
            "client_hints": dict(CLIENT_HINTS_DEFAULT),
            "electron_inject": dict(ELECTRON_INJECT_DEFAULT),
            "force_navigator": True,
        },
        "log_file": "douyin_download.log",
        "proxy": None,
        # --login 抓取到的登录态 Cookie（默认空；写入后自动注入浏览器上下文）
        "cookies": [],
        "cookie": dict(COOKIE_DEFAULTS),
        "photos": dict(PHOTO_DEFAULTS),
        # 多链接写 stdout：reject=默认拒绝(实测拼接会让 ffplay 报一堆 partial file)，
        # -f 才强制拼接；warn=放行但强警告。要逐段成文件请用 -d DIR
        "stdout_multi_links": "reject",
        # 自动强制跟随重定向（浏览器导航 + CDN 下载链）
        "redirect": {
            "follow": True,
            "max_redirects": 20,
            "keep_headers": True,
            "browser_wait_stable_ms": 1500,
            "max_browser_hops": 8,
        },
        # 页面交互：关登录弹窗 + 主动点击播放（不点视频永远不播）
        "interaction": dict(INTERACTION_DEFAULT),
        # 下载完整性：拒绝 206 分片 / 校验长度 / 检查 MP4 box 截断
        "download": dict(DOWNLOAD_DEFAULTS),
        "speed": dict(SPEED_DEFAULTS),
        "video_select": {
            "min_content_length_mb": 2,
            # 小于 0.x MB 的 mp4 是占位/探测/坏流，绝不选中，必须刷新
            "min_real_video_mb": 0.8,
            "prefer_mp4": True,
            "verify_with_head": True,
            "max_page_refresh": 8,
            "head_timeout_sec": 15,
            # 干扰链接：含这些关键词直接跳过。
            # effectcdn=特效素材 CDN；douyinstatic/douyin-pc-web/uuu_=PC 站 UI 占位视频，
            # 实测都是 0.19~0.22MB 的 video/mp4，最容易被误当成作品视频。
            "skip_url_keywords": list(NOISE_URL_KEYWORDS),
            # 路径里一大串哈希值且体积很小 / 非视频类型的请求，不是真实视频
            "skip_hash_like_urls": True,
            # 必须先等 <video> 元素刷出来再抓；刷不出来就继续等待/刷新
            "wait_video_element": True,
            "video_element_timeout_sec": 12,
            "video_element_poll_ms": 400,
            "require_video_source": False,
        },
        "filename": {
            "unparsable_prefix_chars": 2,
            "separator": "_",
            "max_len": 80,
            "append_id_to_normal_title": True,
        },
    }
    if path and os.path.exists(path):
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            try:
                user_cfg = json.load(f)
            except Exception as e:
                print(f"配置文件解析失败，使用默认值: {e}", file=sys.stderr)
                return default
        # 深合并嵌套配置段
        for key in ("video_select", "filename", "redirect", "client_spoof",
                    "interaction", "download", "speed", "cookie", "photos"):
            if key in user_cfg and isinstance(user_cfg[key], dict):
                merged = dict(default[key])
                merged.update(user_cfg[key])
                if key == "client_spoof":
                    # 二级字典：只写一项也不能丢掉其余默认值
                    for sub, base in (
                        ("client_hints", CLIENT_HINTS_DEFAULT),
                        ("client_version", PC_VERSION_DEFAULT),
                        ("electron_inject", ELECTRON_INJECT_DEFAULT),
                        ("viewport", CLIENT_SPOOF_DEFAULT["viewport"]),
                    ):
                        d = dict(base)
                        if isinstance(user_cfg[key].get(sub), dict):
                            d.update(user_cfg[key][sub])
                        merged[sub] = d
                    # extra_globals 再下一层
                    inj = merged.get("electron_inject")
                    if isinstance(inj, dict):
                        eg = dict(ELECTRON_INJECT_DEFAULT["extra_globals"])
                        if isinstance(user_cfg[key].get("electron_inject"), dict) and \
                                isinstance(user_cfg[key]["electron_inject"].get("extra_globals"), dict):
                            eg.update(user_cfg[key]["electron_inject"]["extra_globals"])
                        inj["extra_globals"] = eg
                user_cfg[key] = merged
        default.update(user_cfg)
    return default


# ----------------------------- 健壮解码工具 -----------------------------
#
# 核心原则：任何来自外部（stdin、网络响应体、页面属性、文件）的字符串，
# 都可能含损坏字节或无法解析的字符。统一用“解码时 errors='replace'”
# 把坏字节替换成 U+FFFD（�），保证程序永不抛出 UnicodeDecodeError。
# 文件名/标题中若残留 U+FFFD，视为“不可解析”痕迹，触发降级命名。

REPLACEMENT_CHAR = "\ufffd"  # U+FFFD


def decode_bytes(data: bytes) -> str:
    """把任意字节流解码为字符串：UTF-8 优先，失败回退 GB18030，坏字节一律 U+FFFD。"""
    if not isinstance(data, (bytes, bytearray)):
        return str(data)
    # latin-1 能映射任意字节，配合 errors="replace" 必然成功，
    # 循环一定会在这一档返回；末尾 return 仅用于满足静态类型检查，运行时不可达。
    for enc in ("utf-8", "gb18030", "latin-1"):
        try:
            return data.decode(enc, errors="replace")
        except Exception:
            continue
    return ""


def safe_text(raw) -> str:
    """把任意对象规范为 str，损坏字节用 U+FFFD 替换，绝不抛异常。"""
    if raw is None:
        return ""
    if isinstance(raw, str):
        return raw
    if isinstance(raw, (bytes, bytearray)):
        return decode_bytes(raw)
    return str(raw)


def contains_unparsable(text: str) -> bool:
    """文本中是否含 U+FFFD 或其他“不可解析/控制字符”痕迹。"""
    if not text:
        return True
    if REPLACEMENT_CHAR in text:
        return True
    # 控制字符（除常见空白）视为异常
    if re.search(r"[\x00-\x08\x0b\x0c\x0e-\x1f]", text):
        return True
    return False


ILLEGAL_FILENAME_CHARS = re.compile(r'[\\/:*?"<>|\r\n\t\x00-\x1f]')


def safe_filename(name: str, aweme_id: str = "", max_len: int = 80,
                  prefix_chars: int = 2, separator: str = "_",
                  append_id_to_normal: bool = True) -> str:
    """
    将标题转为安全的文件名：
    - 文件系统非法字符 -> 删除
    - 含 U+FFFD / 控制字符（不可解析）-> 取前 prefix_chars 个有效字符，
      再与 aweme_id 拼接成「前 2 字 + aweme_id」，保证批量任务下不重名
    - 完全无有效字符 / 无标题 -> 「douyin_video + aweme_id」
    - 标题可读时默认按「标题 + aweme_id」命名；append_id_to_normal=False 改回纯标题
    """
    name = safe_text(name)
    aid = ILLEGAL_FILENAME_CHARS.sub("", safe_text(aweme_id).strip())
    sep = ILLEGAL_FILENAME_CHARS.sub("", safe_text(separator) or "_")
    max_len = max(8, int(max_len))
    prefix_chars = max(1, int(prefix_chars))

    if not name:
        return _join_id("douyin_video", aid, max_len, sep)

    cleaned = ILLEGAL_FILENAME_CHARS.sub("", name).strip()

    # 不可解析：U+FFFD / 控制字符，或清洗后为空 -> 前 N 字 + id
    if contains_unparsable(name) or not cleaned:
        kept = []
        for ch in cleaned:
            if ch == REPLACEMENT_CHAR or ch.isspace():
                continue
            kept.append(ch)
            if len(kept) >= prefix_chars:
                break
        prefix = "".join(kept).strip()
        return _join_id(prefix, aid, max_len, sep)

    # 标题可读
    if append_id_to_normal:
        return _join_id(cleaned, aid, max_len, sep)
    return cleaned[:max_len]


def _join_id(prefix: str, aweme_id: str, max_len: int, sep: str = "_") -> str:
    """把前缀与作品标识拼成文件名：优先保留前缀，为 id 段预留空间。"""
    prefix = (prefix or "").strip()
    aweme_id = (aweme_id or "").strip()
    if not prefix:
        prefix = "douyin_video"
    if not aweme_id:
        return prefix[:max_len]
    reserve = len(sep) + len(aweme_id)
    if len(prefix) + reserve > max_len:
        prefix = prefix[: max(1, max_len - reserve)]
    return f"{prefix}{sep}{aweme_id}"[:max_len]


# ----------------------------- 日志 -----------------------------

def setup_logger(log_file: Optional[str]) -> logging.Logger:
    logger = logging.getLogger("douyin")
    logger.setLevel(logging.INFO)
    # 清除旧 handler，避免同一进程内重复初始化导致日志重复打印
    for h in list(logger.handlers):
        logger.removeHandler(h)
        try:
            h.close()
        except Exception:
            pass
    fmt = logging.Formatter("%(asctime)s [%(levelname)s] %(message)s", "%Y-%m-%d %H:%M:%S")
    sh = logging.StreamHandler(sys.stderr)
    sh.setFormatter(fmt)
    logger.addHandler(sh)
    if log_file:
        fh = logging.FileHandler(log_file, encoding="utf-8", errors="replace")
        fh.setFormatter(fmt)
        logger.addHandler(fh)
    return logger


# ----------------------------- 自动强制跟随重定向 -----------------------------
#
# 两层都默认开启：
#  1) 浏览器层：短链 302 -> 作品页，以及页面里 JS / meta refresh / SPA 路由的
#     二次跳转。记录导航链并等 URL 稳定后再嗅探，避免 goto 刚返回就抓半成品页。
#  2) 下载层：抖音 CDN 常把播放地址 302 到带签名的真实文件地址。urllib 默认
#     重定向上限偏低(10)、重复上限 4，且 HEAD 遇 302 会被降级成 GET。统一用
#     自定义 opener 强制跟随：放宽跳数、显式保留 UA/Referer（CDN 会校验）、
#     保持 HEAD 方法、兼容协议相对 Location、记录完整跳转链。

REDIRECT_DEFAULTS = {
    "follow": True,
    "max_redirects": 20,
    "keep_headers": True,
    "browser_wait_stable_ms": 1500,
    "max_browser_hops": 8,
}


def redirect_cfg(cfg: dict) -> dict:
    """取出并补全 redirect 配置段，任何异常都回退到默认值。"""
    rc = dict(REDIRECT_DEFAULTS)
    if isinstance(cfg, dict):
        extra = cfg.get("redirect")
        if isinstance(extra, dict):
            rc.update(extra)
    return rc


# ----------------------------- 下载完整性 -----------------------------
# 抖音真实流 CDN 会对播放请求返回 206 Partial Content + Content-Range。
# 旧版只把响应体读到 EOF 就 rename，CDN 只给一片时会产出「moov 在前、
# mdat 被砍断」的 MP4，ffplay 表现就是一路 `partial file` + 只能播前几秒。
# DOWNLOAD_DEFAULTS 统一定义在文件顶部（与 load_config 共用同一份）。
DOWNLOAD_DEFAULT = DOWNLOAD_DEFAULTS   # 兼容旧引用名

CONTENT_RANGE_RE = re.compile(r"bytes\s+(\d+)\s*-\s*(\d+)\s*/\s*(\d+|\*)", re.I)


def speed_cfg(cfg: Optional[dict]) -> dict:
    sc = dict(SPEED_DEFAULTS)
    if isinstance(cfg, dict) and isinstance(cfg.get("speed"), dict):
        sc.update(cfg["speed"])
    return sc


def download_cfg(cfg: Optional[dict]) -> dict:
    dc = dict(DOWNLOAD_DEFAULTS)
    if isinstance(cfg, dict) and isinstance(cfg.get("download"), dict):
        dc.update(cfg["download"])
    # 兼容两套历史字段名，避免用户只改了其中一个不生效
    dc["max_resume_parts"] = max(1, int(dc.get("max_resume_attempts",
                                               dc.get("max_resume_parts", 32))))
    dc["max_resume_attempts"] = dc["max_resume_parts"]
    dc["read_timeout_sec"] = int(dc.get("timeout_sec",
                                        dc.get("read_timeout_sec", 60)))
    dc["timeout_sec"] = dc["read_timeout_sec"]
    return dc


def parse_content_range(value: str) -> Optional[Tuple[int, int, int]]:
    """解析 'bytes 0-1048575/5242880' -> (start, end, total)；总长 '*' 记为 -1。"""
    m = CONTENT_RANGE_RE.search(safe_text(value))
    if not m:
        return None
    try:
        start, end = int(m.group(1)), int(m.group(2))
        if m.group(3) == "*":
            return (start, end, -1)
        return (start, end, int(m.group(3)))
    except (ValueError, TypeError):
        return None


def response_expected_size(r) -> Tuple[Optional[int], Optional[Tuple[int, int, int]]]:
    """取「完整资源总长」：优先 Content-Range 的 total，其次 Content-Length。"""
    cr = None
    try:
        cr = parse_content_range(r.headers.get("Content-Range", ""))
    except Exception:
        pass
    if cr and cr[2] > 0:
        return cr[2], cr
    cl = None
    try:
        raw = r.headers.get("Content-Length")
        if raw:
            cl = int(raw)
    except (ValueError, TypeError):
        pass
    return cl, cr


class _NoRedirectHandler(urllib.request.HTTPRedirectHandler):
    """follow=false（调试用）时明确报错，而不是静默拿到 3xx 空响应。"""

    def http_error_302(self, req, fp, code, msg, headers):
        raise urllib.error.HTTPError(
            req.full_url, code,
            f"收到 {code} 重定向但 redirect.follow=false，已拒绝跟随: "
            f"{safe_text(headers.get('Location', ''))}", headers, fp)

    http_error_301 = http_error_303 = http_error_307 = http_error_308 = http_error_302


class ForceRedirectHandler(urllib.request.HTTPRedirectHandler):
    """
    强制跟随 301/302/303/307/308：
      - 提高重定向次数 / 重复次数上限（父类默认 10 / 4 偏小）
      - 跨跳保留 User-Agent / Referer 等自定义头，避免 CDN 校验失败
      - 兼容协议相对(//host/path)与相对 Location
      - 记录完整跳转链，便于排查「短链 -> 作品页 -> CDN」的多级跳转
    """
    max_repeats = 20
    max_redirections = 40

    def __init__(self, max_redirects=20, keep_headers=True):
        self.max_redirects = max(1, int(max_redirects))
        self.keep_headers = bool(keep_headers)
        self.chain = []  # [(code, from_url, to_url)]

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        raw = safe_text(newurl).strip()
        if not raw:
            return None
        # 协议相对写法 //cdn.xxx/path -> 继承当前 scheme
        if raw.startswith("//"):
            raw = (urlparse(req.full_url).scheme or "https") + ":" + raw
        target = urljoin(req.full_url, raw)
        self.chain.append((code, req.full_url, target))
        if len(self.chain) > self.max_redirects:
            raise urllib.error.HTTPError(
                req.full_url, code,
                f"重定向次数超过上限 {self.max_redirects}", headers, fp)
        new = super().redirect_request(req, fp, code, msg, headers, target)
        if new is None:
            return None
        # 父类构造的新 Request 默认是 GET；HEAD 复核遇 302 不能变成整段 GET 下载
        if req.get_method() == "HEAD":
            new.method = "HEAD"
        if self.keep_headers:
            # 父类会复制非 Content-* 头，这里再兜底补齐，防止第三方 handler 丢头
            for k, v in req.header_items():
                if k.lower() in ("content-length", "content-type", "host"):
                    continue
                if k not in new.headers:
                    new.add_header(k, v)
        return new

    # 所有 3xx 都按 302 的跟随逻辑处理（含较新 Python 才内置的 308）
    http_error_301 = urllib.request.HTTPRedirectHandler.http_error_302
    http_error_303 = urllib.request.HTTPRedirectHandler.http_error_302
    http_error_307 = urllib.request.HTTPRedirectHandler.http_error_302
    http_error_308 = urllib.request.HTTPRedirectHandler.http_error_302


def build_download_opener(cfg: Optional[dict] = None,
                          logger: Optional[logging.Logger] = None):
    """返回 (opener, handler)；handler.chain 是跳转链，follow=false 时 handler 为 None。"""
    rc = redirect_cfg(cfg or {})
    # 抖音部分 CDN 节点证书链不完整，按模块说明关闭 TLS 校验
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    https = urllib.request.HTTPSHandler(context=ctx)
    if not rc.get("follow", True):
        if logger:
            logger.warning("redirect.follow=false：本次不跟随重定向")
        return urllib.request.build_opener(https, _NoRedirectHandler()), None
    handler = ForceRedirectHandler(
        max_redirects=rc.get("max_redirects", 20),
        keep_headers=rc.get("keep_headers", True),
    )
    return urllib.request.build_opener(https, handler), handler


def log_redirect_chain(logger, start_url: str, handler, final_url: str):
    """把跳转链打到日志，便于排查 302 到错误域名 / 死循环。"""
    if not logger or handler is None or not handler.chain:
        return
    logger.info(f"[重定向] 共 {len(handler.chain)} 跳，起始: {start_url}")
    for i, (code, src, dst) in enumerate(handler.chain, 1):
        logger.info(f"[重定向]   {i}. {code} {src} -> {dst}")
    if final_url and final_url != start_url:
        logger.info(f"[重定向] 最终地址: {final_url}")


def follow_browser_redirects(page, short_url: str, cfg: dict,
                             logger: logging.Logger) -> Optional[str]:
    """
    强制走完浏览器导航的重定向链，并等待前端(JS/meta refresh/SPA)跳转稳定。
    返回最终 page.url；导航失败返回 None。
    """
    rc = redirect_cfg(cfg)
    try:
        resp = page.goto(short_url, wait_until="domcontentloaded",
                         timeout=int(cfg.get("navigation_timeout_ms", 60000)))
    except Exception as e:
        logger.error(f"页面导航失败: {e}")
        return None
    if resp is None:
        logger.error("页面未返回响应")
        return None

    # Playwright 默认已跟随 HTTP 3xx，这里把链路取出来记录
    chain = []
    try:
        req = resp.request
        while req is not None and len(chain) < 32:
            chain.append(req.url)
            req = req.redirected_from
        chain.reverse()
    except Exception:
        chain = []

    # 前端二次跳转：轮询直到 URL 连续稳定，或达到等待上限 / 跳数上限
    stable_ms = max(0, int(rc.get("browser_wait_stable_ms", 1500)))
    max_hops = max(1, int(rc.get("max_browser_hops", 8)))
    step_ms = 250
    waited, settled, hops = 0, 0, 0
    last = page.url
    while waited < stable_ms and settled < 2 and hops < max_hops:
        time.sleep(step_ms / 1000.0)
        waited += step_ms
        try:
            cur = page.url
        except Exception:
            break
        if cur == last:
            settled += 1
        else:
            settled, hops = 0, hops + 1
            last = cur
            if not chain or chain[-1] != cur:
                chain.append(cur)

    final_url = page.url
    if chain and chain[-1] != final_url:
        chain.append(final_url)
    if len(chain) > 1:
        logger.info("[重定向] 浏览器跳转链: " + " -> ".join(chain))
        logger.info(f"[重定向] 最终页面: {final_url}")
    return final_url


# ----------------------------- 时长解析（来自播放器 DOM） -----------------------------
# 抖音 PC 播放器把总时长直接写在 DOM 里，是最权威的下限来源：
#   <xg-icon class="xgplayer-time" data-index="2">
#     <span class="time-current">00:11</span>
#     <span class="time-separator">/</span>
#     <span class="time-duration">00:13</span>   <- 取这个
#     <span class="time-live-tag">直播</span>     <- 直播无时长，返回 None
#   </xg-icon>
TIME_DURATION_RE = re.compile(r"(\d{1,3}):([0-5]?\d)(?::([0-5]?\d))?")


def parse_duration_text(text: str) -> Optional[int]:
    """'00:13' -> 13；'01:02:03' -> 3723；非法/空 -> None。"""
    t = safe_text(text).strip()
    if not t:
        return None
    m = TIME_DURATION_RE.fullmatch(t)
    if not m:
        return None
    a, b, c = m.group(1), m.group(2), m.group(3)
    try:
        if c is None:
            return int(a) * 60 + int(b)
        return int(a) * 3600 + int(b) * 60 + int(c)
    except (ValueError, TypeError):
        return None


def extract_duration_from_page(page, logger: logging.Logger) -> Optional[int]:
    """从 xgplayer 的 .time-duration 读总时长；直播/取不到返回 None。"""
    selectors = (
        ".xgplayer-time .time-duration",
        "[class*='xgplayer-time'] .time-duration",
        ".time-duration",
    )
    for sel in selectors:
        try:
            els = page.query_selector_all(sel)
            for el in els:
                raw = el.inner_text() or el.text_content() or ""
                sec = parse_duration_text(raw)
                if sec is not None and sec > 0:
                    logger.info(f"[时长] 从播放器 DOM 读到总时长: {raw.strip()} "
                                f"= {sec}s（用作 --minutes 的下限）")
                    return sec
        except Exception:
            continue
    try:
        if page.query_selector(".xgplayer-time .time-live-tag[style*='block'], "
                               ".time-live-tag"):
            logger.info("[时长] 检测到直播标记，无总时长，--minutes 下限不生效")
            return None
    except Exception:
        pass
    logger.debug("[时长] 未从 xgplayer DOM 取到总时长")
    return None


def resolve_target_seconds(cfg: dict, duration_sec: Optional[int],
                           logger: logging.Logger) -> Optional[float]:
    """
    --minutes N -> 目标秒数。按「不能低于视频时长」钳制：
      N*60 <  time-duration -> 自动提升到完整时长（或 --allow-clip 时显式放行）
      N*60 >= time-duration -> 等于完整下载
    返回 None 表示未指定 --minutes（完全不干预）。
    """
    minutes = cfg.get("clip_minutes")
    if minutes is None:
        return None
    want = float(minutes) * 60.0
    if want <= 0:
        logger.warning("--minutes 非正数，已忽略，按完整文件下载")
        return None
    allow_clip = bool(cfg.get("allow_clip", False))
    floor = float(duration_sec or 0)
    if floor > 0 and want < floor:
        if allow_clip:
            logger.warning(f"⚠ --allow-clip 已放行：只下 {minutes} 分钟 "
                           f"({want:.0f}s)，低于视频总时长 {floor:.0f}s")
            return want
        logger.warning(f"[时长] 指定 --minutes {minutes} ({want:.0f}s) "
                       f"低于视频总时长 {floor:.0f}s；按『不能低于视频时长』"
                       f"自动提升到完整 {floor:.0f}s，并更新 MP4 头部/补结束")
        return floor
    if floor > 0:
        logger.info(f"[时长] --minutes {minutes} ({want:.0f}s) ≥ 总时长 "
                    f"{floor:.0f}s，按完整文件下载并更新头部")
    else:
        logger.info(f"[时长] 未取到 DOM 总时长，--minutes {minutes} 仅作上限标记，"
                    "仍下载完整文件（避免产出截断 MP4）")
    return want


# ----------------------------- 登录态 Cookie 模块 -----------------------------

def spoofed_context_kwargs(cfg: dict) -> dict:
    """浏览器上下文的 PC 客户端指纹；正常解析与 --login 共用同一套参数。"""
    sp = spoof_cfg(cfg)
    return dict(
        user_agent=effective_ua(cfg),
        viewport=sp["viewport"],
        device_scale_factor=sp["device_scale_factor"],
        is_mobile=sp["is_mobile"],
        has_touch=sp["has_touch"],
        locale=sp["locale"],
        timezone_id=sp["timezone_id"],
        extra_http_headers=dict(sp["client_hints"]),
    )


def cookie_cfg(cfg: Optional[dict]) -> dict:
    cc = dict(COOKIE_DEFAULTS)
    if isinstance(cfg, dict) and isinstance(cfg.get("cookie"), dict):
        cc.update(cfg["cookie"])
    return cc


def login_state_names(cookies: List[dict]) -> List[str]:
    """返回真正证明「已登录」的 Cookie 名（只列名，不含值）。

    - 单独命中 sessionid / sessionid_ss 即可；
    - 或 sid_guard 与 (uid_tt|uid_tt_ss) 同时命中；
    - 游客设备 Cookie（odin_tt / UIFID / ttwid / csrf...）一律不算。
    """
    valid = set()
    for c in cookies or []:
        n = str(c.get("name", "")).strip()
        v = safe_text(str(c.get("value", "")))
        if n and len(v) >= 6 and n not in GUEST_COOKIE_NAMES:
            valid.add(n)
    hit = sorted(valid & STRONG_LOGIN_COOKIES)
    if (valid & LOGIN_PAIR_A) and (valid & LOGIN_PAIR_B):
        hit += sorted((valid & LOGIN_PAIR_A) | (valid & LOGIN_PAIR_B))
    return sorted(set(hit))


def is_logged_in(cookies: List[dict]) -> bool:
    """只有真登录会话 Cookie 才算；游客态返回 False。"""
    return bool(login_state_names(cookies))


def guest_cookie_count(cookies: List[dict]) -> int:
    """诊断用：这批 Cookie 里有多少条是游客设备 Cookie。"""
    return sum(1 for c in cookies or []
               if str(c.get("name", "")).strip() in GUEST_COOKIE_NAMES)


def cookie_signature(cookies: List[dict]) -> str:
    """用于判断登录后 Cookie 是否已稳定（异步下发的 sessionid 会再变一两次）。"""
    parts = []
    for c in sorted(cookies or [], key=lambda x: (
            str(x.get("domain", "")), str(x.get("name", "")))):
        parts.append(f"{c.get('domain','')}|{c.get('name','')}={c.get('value','')}")
    return hashlib.md5("\n".join(parts).encode("utf-8", "replace")).hexdigest()


def sanitize_cookies(cookies: List[dict], cfg: Optional[dict] = None,
                     logger: Optional[logging.Logger] = None) -> List[dict]:
    """
    规范化成 Playwright add_cookies 能直接吃的格式：
    白名单字段、剔除过期、修正 sameSite、同名同域去重（保留最后一个）。
    """
    cc = cookie_cfg(cfg)
    now = time.time()
    out: Dict[str, dict] = {}
    dropped = 0
    for c in cookies or []:
        name = str(c.get("name", "")).strip()
        value = str(c.get("value", ""))
        if not name or not value:
            dropped += 1
            continue
        item = {k: v for k, v in c.items() if k in COOKIE_ALLOWED_KEYS}
        item["name"], item["value"] = name, value
        exp = item.get("expires")
        if exp is None or exp == "":
            item.pop("expires", None)
        else:
            try:
                exp = float(exp)
            except (TypeError, ValueError):
                item.pop("expires", None)
                exp = None
            if exp is not None:
                if exp <= 0:                      # -1 = 会话 Cookie
                    if not cc.get("keep_session_cookies", True):
                        dropped += 1
                        continue
                    item["expires"] = -1
                elif cc.get("filter_expired", True) and exp <= now:
                    dropped += 1
                    continue
                else:
                    item["expires"] = exp
        ss = str(item.get("sameSite", "")).strip().capitalize()
        if ss == "None" and not item.get("secure"):
            ss = "Lax"                            # Playwright 要求 None 必须配 Secure
        if ss in ("Strict", "Lax", "None"):
            item["sameSite"] = ss
        else:
            item.pop("sameSite", None)
        if not item.get("domain") and not item.get("url"):
            dropped += 1
            continue
        item.setdefault("path", "/")
        out[f"{item.get('domain','')}|{item.get('url','')}|{name}"] = item
    if dropped and logger:
        logger.info(f"[Cookie] 清理掉 {dropped} 条无效/过期 Cookie")
    return list(out.values())


def inject_cookies(context, cfg: dict, logger: logging.Logger) -> int:
    """每次 new_context 后把 config.json 里的登录态注入浏览器。返回注入条数。"""
    cc = cookie_cfg(cfg)
    raw = (cfg or {}).get("cookies") or []
    if not raw:
        return 0
    if not cc.get("auto_inject", True):
        logger.info("[Cookie] auto_inject=false，跳过注入")
        return 0
    cookies = sanitize_cookies(raw, cfg, logger)
    if not cookies:
        logger.warning("[Cookie] 配置里的 Cookie 全部无效/过期，未注入；"
                       "请重新运行 --login")
        return 0
    if not is_logged_in(cookies):
        # 不阻断下载（游客 Cookie 无害），但必须让用户知道「并未登录」
        logger.warning(
            f"[Cookie] 配置中的 {len(cookies)} 条 Cookie 不含登录态"
            f"（{guest_cookie_count(cookies)} 条为游客设备 Cookie），"
            "本次按【游客身份】下载；如需登录态请运行 --login，"
            "或 --clear-cookies 清掉这批游客 Cookie")
    try:
        context.add_cookies(cookies)
    except Exception as e:
        logger.warning(f"[Cookie] 批量注入失败({e})，改为逐条注入")
        ok = 0
        accepted = []
        for c in cookies:
            try:
                context.add_cookies([c]); ok += 1; accepted.append(c)
            except Exception:
                pass
        if ok == 0:
            logger.error("[Cookie] 登录态逐条注入全部失败，本次未注入任何 Cookie；"
                         "请重新运行 --login 刷新登录态")
            return 0
        cookies = accepted
    names = ", ".join(sorted({str(c["name"]) for c in cookies}))
    if cc.get("log_names_only", True):
        logger.info(f"[Cookie] 已注入 {len(cookies)} 条登录态 Cookie: {names} "
                    f"（值已隐藏；保存于 {cfg.get('cookies_saved_at', '未知时间')}）")
    else:
        logger.info(f"[Cookie] 已注入 {len(cookies)} 条登录态 Cookie")
    return len(cookies)


def cookie_header(cfg: dict) -> str:
    """可选：把 douyin 域 Cookie 拼成下载请求头（默认关闭，避免外发到 CDN）。"""
    cc = cookie_cfg(cfg)
    if not cc.get("inject_to_download", False):
        return ""
    parts = []
    for c in (cfg.get("cookies") or []):
        dom = str(c.get("domain", ""))
        if "douyin" not in dom.lower():
            continue
        n, v = str(c.get("name", "")), str(c.get("value", ""))
        if n and v:
            parts.append(f"{n}={v}")
    return "; ".join(parts)


def _atomic_write_config(path: str, data: dict, logger: logging.Logger) -> bool:
    """先写 .tmp 再 os.replace，避免中途失败把 config.json 写坏。"""
    tmp = str(path) + ".tmp"
    try:
        with io.open(tmp, "w", encoding="utf-8") as f:
            json.dump(data, f, ensure_ascii=False, indent=2)
            f.write("\n")
        os.replace(tmp, str(path))
        # 某些文件系统（overlay / 挂载盘）会静默忽略 chmod：校验实际权限，
        # 不生效就明确提醒用户手动收紧，避免凭据文件保持世界可读
        want = int(cookie_cfg(data).get("file_mode", 0o600))
        try:
            os.chmod(str(path), want)
            got = stat.S_IMODE(os.stat(str(path)).st_mode)
            if got != want:
                logger.warning(f"[Cookie] 文件系统未生效 chmod {oct(want)}"
                               f"（实际 {oct(got)}）；请手动执行 "
                               f"chmod 600 {path} 以保护登录凭据")
        except OSError as e:
            logger.warning(f"[Cookie] 无法设置 {oct(want)} 权限({e})；"
                           f"请手动执行 chmod 600 {path}")
        return True
    except Exception as e:
        logger.error(f"[Cookie] 写回配置失败: {e}")
        try:
            if os.path.exists(tmp):
                os.remove(tmp)
        except OSError:
            pass
        return False


def save_cookies_to_config(cookies: List[dict], path: str, cfg: dict,
                           logger: logging.Logger, login_url: str = "",
                           require_login: bool = True) -> bool:
    """登录成功后：清洗 -> 复核登录态 -> 写回 config.json -> chmod 0600。"""
    cc = cookie_cfg(cfg)
    clean = sanitize_cookies(cookies, cfg, logger)
    if not clean:
        logger.error("[Cookie] 未取到有效 Cookie，拒绝写入空配置")
        return False
    # 硬闸：只有游客设备 Cookie 时绝不写盘（否则会污染后续所有运行）
    if require_login and cc.get("require_login_before_save", True):
        names = login_state_names(clean)
        if not names:
            logger.error(
                "[Cookie] 拒绝写入：这批 Cookie 只有游客设备态（"
                + str(guest_cookie_count(clean)) + " 条游客 Cookie，"
                "未发现 sessionid / sessionid_ss / sid_guard+uid_tt）。"
                "登录尚未完成，config.json 保持不变")
            return False
        logger.info(f"[Cookie] 登录态复核通过，依据: {', '.join(names)}（值已隐藏）")
    try:
        with io.open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
    except Exception:
        data = {}
    data["cookies"] = clean
    data["cookies_saved_at"] = datetime.now().isoformat(timespec="seconds")
    data["cookies_login_url"] = safe_text(login_url)
    data["cookies_count"] = len(clean)
    if not _atomic_write_config(path, data, logger):
        return False
    names = ", ".join(sorted({str(c["name"]) for c in clean}))
    logger.info(f"[登录] 已写入 {len(clean)} 条最新 Cookie -> {path}")
    if cc.get("log_names_only", True):
        logger.info(f"[登录] Cookie 名单: {names}（值已隐藏，不写入日志）")
    logger.info("[登录] 配置文件权限已设为 0600；请勿把 config.json 提交到 git "
                "或分享给他人（它现在等价于账号登录凭据）")
    logger.info("[登录] 后续运行会自动注入这些 Cookie，无需再次登录；"
                "失效后重新跑一次 --login 即可")
    return True


def clear_cookies_in_config(path: str, logger: logging.Logger) -> bool:
    try:
        with io.open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
    except Exception as e:
        logger.error(f"[Cookie] 读取配置失败: {e}")
        return False
    for k in ("cookies", "cookies_saved_at", "cookies_login_url", "cookies_count"):
        data.pop(k, None)
    ok = _atomic_write_config(path, data, logger)
    if ok:
        logger.info(f"[Cookie] 已清除 {path} 中的登录态 Cookie")
    return ok


def do_login(cfg: dict, config_path: str, logger: logging.Logger,
             login_url: Optional[str] = None) -> bool:
    """
    有头浏览器打开抖音 -> 等人工登录 -> 一检测到登录态 Cookie 就连续取样，
    等签名稳定后立刻抓取最新全量 Cookie 并写回 config.json。
    """
    cc = cookie_cfg(cfg)
    cfg = dict(cfg)
    cfg["headless"] = False                 # 登录必须有头，人工扫码
    cfg["stdout_mode"] = False
    url = safe_text(login_url or cc.get("login_page") or "https://www.douyin.com/")
    timeout = max(10, int(cc.get("login_wait_timeout_sec", 300)))
    poll = max(0.1, int(cc.get("login_poll_ms", 400)) / 1000.0)
    stable_need = max(1, int(cc.get("login_stable_checks", 3)))
    stable_step = max(0.1, int(cc.get("login_stable_interval_ms", 400)) / 1000.0)

    logger.info("========== 登录模式：只抓取 Cookie，不下载任何视频 ==========")
    logger.info(f"[登录] 打开有头浏览器（强制 headless=false）: {url}")
    browser = None
    context = None
    try:
        with sync_playwright() as pw:
            browser = _launch_browser(pw, cfg, logger)
            context = browser.new_context(**spoofed_context_kwargs(cfg))
            sp = spoof_cfg(cfg)
            if sp.get("force_navigator"):
                context.add_init_script(build_client_init_script(cfg))
            # 只有 config 里确实是登录态才注入（允许秒退）；
            # 游客态 Cookie 绝不注入，否则会污染判定、形成「永远秒退」死锁
            existing = cfg.get("cookies") or []
            if existing and is_logged_in(existing) and cc.get("reuse_existing_login", True):
                inject_cookies(context, cfg, logger)
                logger.info("[登录] 配置中已有有效登录态，注入后可直接秒退")
            elif existing:
                logger.warning(
                    f"[登录] 忽略配置中的 {len(existing)} 条旧 Cookie：不含登录态"
                    f"（{guest_cookie_count(existing)} 条为游客设备 Cookie，疑似上次误写），"
                    "本次使用全新上下文登录")
                logger.info("[登录] 提示：可先运行 --clear-cookies 彻底清空")
            page = context.new_page()
            try:
                page.goto(url, wait_until="domcontentloaded",
                          timeout=int(cfg.get("navigation_timeout_ms", 60000)))
            except Exception as e:
                logger.warning(f"[登录] 页面加载提示（继续等待登录）: {e}")

            if cc.get("trigger_login_button", True):
                for sel in ("[data-e2e='login-button']", "[class*='login-btn' i]",
                            "text=登录", "[class*='login' i][class*='btn' i]"):
                    try:
                        el = page.query_selector(sel)
                        if el:
                            el.click(timeout=2000)
                            logger.info(f"[登录] 已尝试点开登录弹窗: {sel}")
                            break
                    except Exception:
                        continue

            logger.info("[登录] 请在浏览器窗口里完成登录（扫码 / 手机号 / 验证码）。")
            logger.info(f"[登录] 每 {poll:.2f}s 检测一次登录态 Cookie，"
                        f"成功后立刻抓取最新值写入 {config_path}；最长等待 {timeout}s。")

            deadline = time.time() + timeout
            latest = []
            logged = False
            while time.time() < deadline:
                try:
                    latest = context.cookies()
                except Exception as e:
                    logger.debug(f"[登录] 读取 Cookie 暂失败: {e}")
                    time.sleep(poll)
                    continue
                hits = login_state_names(latest)
                if hits:
                    logger.info(f"[登录] 检测到登录态 Cookie: {', '.join(hits)}（值已隐藏）")
                    logged = True
                    break
                time.sleep(poll)

            if not logged:
                logger.error(f"[登录] 等待 {timeout}s 仍未检测到登录态 Cookie，"
                             "未写入配置（原有 Cookie 保持不变）。"
                             "可加 --login-timeout 600 延长等待，或确认已完成扫码")
                return False

            logger.info("[登录] ✓ 检测到登录态，正在等 Cookie 稳定后抓取最新值...")
            confirm_need = max(1, int(cc.get("login_confirm_checks", 2)))
            sig, stable, confirmed = "", 0, 0
            guard = 0
            while stable < stable_need and guard < 200:
                guard += 1
                time.sleep(stable_step)
                try:
                    cur = context.cookies()
                except Exception:
                    cur = latest
                latest = cur
                # 每次取样都必须仍是登录态：中途退回游客态立即作废
                if not is_logged_in(cur):
                    logger.warning("[登录] 取样中登录态消失（疑似未真正完成登录），放弃本次结果")
                    return False
                confirmed += 1
                cur_sig = cookie_signature(cur)
                if cur_sig == sig:
                    stable += 1
                    if stable >= stable_need and confirmed >= confirm_need:
                        break
                else:
                    sig, stable = cur_sig, 0
            if stable < stable_need or confirmed < confirm_need:
                logger.error("[登录] Cookie 在观察窗口内未稳定为登录态，拒绝写入")
                return False
            names = login_state_names(latest)
            logger.info(f"[登录] Cookie 已稳定（连续 {stable_need} 次签名一致，"
                        f"{confirmed} 次登录态确认），共 {len(latest)} 条；"
                        f"登录依据: {', '.join(names)}，立刻写回配置")
            try:
                final_url = page.url
            except Exception:
                final_url = url
            return save_cookies_to_config(latest, config_path, cfg, logger,
                                          login_url=final_url)
    except Exception as e:
        logger.error(f"[登录] 流程异常: {e}")
        return False
    finally:
        if context:
            try: context.close()
            except Exception: pass
        if browser:
            try: browser.close()
            except Exception: pass


# ----------------------------- 链接解析 -----------------------------

# 短链：https://v.douyin.com/xxxx/  （分享文案里的主要形态）
SHORT_URL_PATTERN = re.compile(r"https?://v\.douyin\.com/[A-Za-z0-9_-]+/?", re.I)
# 长链：www.douyin.com / www.iesdouyin.com 的 video|note|share/video 作品页
# 尾部只收 URL 合法字符，遇到中文、空格、分享口令(如 ":5pm OKw:/")自动截断
LONG_URL_PATTERN = re.compile(
    r"https?://(?:www\.)?(?:douyin\.com|iesdouyin\.com)/(?:share/)?"
    r"(?:video|note)/[A-Za-z0-9_-]+(?:[/?#][A-Za-z0-9_?&=/%.\-]*)?",
    re.I,
)
# 站内弹窗形态：/discover?modal_id=xxx、/user/xxx?modal_id=xxx 等。
# 这类页面本身不是作品页，打开后还要再跳，统一规范化成 /video/<id> 更稳。
MODAL_URL_PATTERN = re.compile(
    r"https?://(?:www\.)?(?:douyin\.com|iesdouyin\.com)/"
    r"(?:discover|user/[A-Za-z0-9_.-]+|search/[A-Za-z0-9_.-]+)"
    r"\?[A-Za-z0-9_?&=/%.\-]*modal_id=[A-Za-z0-9_-]{6,}"
    r"[A-Za-z0-9_?&=/%.\-]*",
    re.I,
)
MODAL_ID_PATTERN = re.compile(r"modal_id=([A-Za-z0-9_-]{6,})", re.I)

# 合并成一条正则做单次 findall，保留链接在原文中的出现顺序。
# 顺序很重要：长链分支在前，避免 /video/<id>?modal_id=... 被弹窗分支抢先改写。
DOUYIN_URL_PATTERN = re.compile(
    LONG_URL_PATTERN.pattern + "|" + SHORT_URL_PATTERN.pattern + "|"
    + MODAL_URL_PATTERN.pattern, re.I
)
# 兼容旧调用名
URL_PATTERN = DOUYIN_URL_PATTERN


def normalize_loose_url(token: str) -> str:
    """
    允许「省略 url 开头仅保留后面」，也兼容用户用引号把整串包起来：
      v.douyin.com/91uhqzZ4Iy4/          -> https://v.douyin.com/91uhqzZ4Iy4/
      www.douyin.com/video/7679...       -> https://www.douyin.com/video/7679...
      //v.douyin.com/xxx/                -> https://v.douyin.com/xxx/
      91uhqzZ4Iy4/                       -> https://v.douyin.com/91uhqzZ4Iy4/
      /video/7679...                     -> https://www.douyin.com/video/7679...
      https://...                        -> 原样
    """
    t = safe_text(token).strip().strip("\"'“”‘’").strip()
    if not t:
        return ""
    if t.startswith("//"):
        t = "https:" + t
    if re.match(r"^https?://", t, re.I):
        return t
    if t.startswith("/"):
        return "https://www.douyin.com" + t
    if re.match(r"^(?:www\.)?(?:v\.douyin\.com|douyin\.com|iesdouyin\.com)/", t, re.I):
        return "https://" + t
    # 纯短链码（分享口令里抠出来的那一段）
    if re.match(r"^[A-Za-z0-9_-]{4,}/?$", t):
        return "https://v.douyin.com/" + t.rstrip("/") + "/"
    return "https://" + t


def parse_url_inputs(tokens: List[str], stdin_text: str) -> List[str]:
    """
    合并命令行位置参数与 stdin；位置参数优先（给了就不等 Ctrl+D）。
    一个引号里塞多个 URL 也能靠 extract_urls 全部抠出来。
    """
    chunks = []
    for t in tokens or []:
        # 一个引号里塞了多个用空白分隔的链接，或整段分享文案，都逐个归一化
        for piece in re.split(r"\s+", safe_text(t).strip()):
            if not piece:
                continue
            n = normalize_loose_url(piece)
            if n:
                chunks.append(n)
    if not chunks and stdin_text and stdin_text.strip():
        chunks.append(safe_text(stdin_text))
    if not chunks:
        return []
    return extract_urls("\n".join(chunks))


def normalize_douyin_url(url: str) -> str:
    """把各种形态统一成可直接 goto 的作品地址。"""
    # 弹窗链接 -> /video/<id>；已是 /video|note 的作品页不改写，避免改错 id
    mm = MODAL_ID_PATTERN.search(url)
    if mm and "/video/" not in url and "/note/" not in url:
        return "https://www.douyin.com/video/" + mm.group(1)
    # 短链补全尾斜杠；长链尾部可能带 query，不能乱补
    if "v.douyin.com" in url and not url.endswith("/"):
        return url + "/"
    return url


def extract_urls(text: str) -> List[str]:
    """
    从分享文案或纯文本中提取抖音链接，按出现顺序去重。
    支持短链、作品长链、modal_id 弹窗链接；统一规范化后可直接 goto。
    """
    text = safe_text(text)
    found = DOUYIN_URL_PATTERN.findall(text)
    # 先归一化再去重，避免同一作品的不同链接形态被当成两条
    normalized = [normalize_douyin_url(u) for u in found]
    # 保序去重：分享文案里常把同一链接粘贴多次，避免重复下载
    return list(dict.fromkeys(normalized))


# 向后兼容别名
extract_short_urls = extract_urls


# ----------------------------- 视频源嗅探 -----------------------------

VIDEO_EXT = re.compile(r"\.(mp4|m4s|m3u8|ts|flv|mov)(\?|$)", re.I)
VIDEO_MIME = re.compile(
    r"video/|application/vnd\.apple\.mpegurl|application/x-mpegurl|application/octet-stream", re.I
)
# 真实视频文件 vs HLS 播放列表：后者是纯文本，绝不能当成 mp4 下载
VIDEO_FILE_EXT = re.compile(r"\.(mp4|m4s|mov|flv)(\?|$)", re.I)
PLAYLIST_EXT = re.compile(r"\.m3u8(\?|$)", re.I)
# NOISE_URL_KEYWORDS 已在文件顶部定义（配置默认值也复用它）
# 路径里一整段 24+ 位十六进制（特效素材/埋点/签名片段）。
# 实跑样本：c6b2f994c3b532d088af631d1b6c 是 28 位、
# c6b2f994c3b532d088af631d1b6c09e3.mp4 是 36 位且后接 .mp4，
# 故门槛取 24、边界允许 '.' 与常见后缀，避免漏掉带扩展名的素材链接。
HASH_LIKE_PATH = re.compile(
    r"/[0-9a-f]{24,}(?:\.[A-Za-z0-9]{1,8})?(?:[/?#]|$)", re.I
)


def short_url_for_log(url: str, head: int = 58, tail: int = 34) -> str:
    """日志里保留 URL 首尾：头部看域名，尾部看扩展名，避免把 .mp4 截掉造成误判。"""
    u = safe_text(url)
    if len(u) <= head + tail + 3:
        return u
    return u[:head] + "…" + u[-tail:]


def is_real_cdn_host(url: str, real_hosts=None) -> bool:
    """是否命中真实作品视频 CDN（如 v26-webf.douyinvod.com）。"""
    low = safe_text(url).lower()
    for kw in (real_hosts or REAL_VIDEO_HOST_KEYWORDS):
        if kw and safe_text(kw).strip().lower() in low:
            return True
    return False


def is_noise_candidate(url: str, size: int, ctype: str,
                       keywords, skip_hash_like: bool,
                       min_real_bytes: int, real_hosts=None) -> bool:
    """
    干扰链接判定：
      1) 命中 skip_url_keywords（默认 effectcdn）-> 无条件跳过
      2) 路径里一大串哈希值，且「体积明确偏小」或「既无视频扩展名又非 video/*」-> 跳过
    size=0 表示响应头没给 Content-Length（真实 CDN 常见），不能据此判成噪声；
    真实视频 CDN 域名（douyinvod.com）+ video/* 一律豁免，交给 HEAD 复核。
    """
    low = safe_text(url).lower()
    for kw in keywords or []:
        if kw and safe_text(kw).strip().lower() in low:
            return True
    if not skip_hash_like or not HASH_LIKE_PATH.search(url):
        return False
    ct = safe_text(ctype).lower()
    is_video = bool(VIDEO_FILE_EXT.search(url)) or "video/" in ct
    # 真实作品 CDN：即便路径是长哈希、响应头没给长度，也不是特效素材
    if is_real_cdn_host(url, real_hosts) and is_video:
        return False
    if size > 0 and size < min_real_bytes:
        return True
    if not is_video:
        return True
    return False


def validate_video_source(url: str, size_bytes: int, video_select: dict,
                          logger: logging.Logger) -> bool:
    """
    下载前最后一道硬闸（不依赖 sniff 的具体实现，配置被改坏也能兜住）：
      - 命中干扰关键词（effectcdn / UI 占位素材）一律拒绝
      - 小于 min_real_video_mb 的异常 mp4 一律拒绝
      - m3u8 播放列表一律拒绝
    """
    min_real_mb = max(0.0, float(video_select.get("min_real_video_mb", 0.8)))
    min_real_bytes = int(min_real_mb * 1024 * 1024)
    kws = video_select.get("skip_url_keywords") or NOISE_URL_KEYWORDS
    low = safe_text(url).lower()
    for kw in kws:
        if kw and safe_text(kw).strip().lower() in low:
            logger.error(f"拒绝下载：命中干扰链接关键词 {kw!r} -> "
                         f"{short_url_for_log(url)}")
            return False
    if PLAYLIST_EXT.search(url):
        logger.error("拒绝下载：m3u8/HLS 播放列表不是视频文件")
        return False
    if size_bytes and size_bytes < min_real_bytes:
        logger.error(f"拒绝下载：仅 {size_bytes / 1024 / 1024:.2f}MB "
                     f"(< {min_real_mb}MB)，属异常小 mp4")
        return False
    return True


def dismiss_login_overlay(page, interaction: dict,
                           logger: logging.Logger) -> bool:
    """
    关掉「登录后免费畅享高清视频」浮层（xc.txt 实测 DOM）。
    不点掉它，播放器永远不会触发真实视频请求 —— 这是抓不到 douyinvod 流的根因。
    顺序：ESC -> 点关闭 X -> 点遮罩外 -> 兜底直接 DOM 移除 + 解锁滚动。
    SPA 可能重新弹出，故在一轮里重试 max_dismiss_retries 次。
    返回本轮是否确实处理过浮层。
    """
    if not interaction.get("dismiss_login_overlay", True):
        return False
    overlay_sels = interaction.get("login_overlay_selectors") or LOGIN_OVERLAY_SELECTORS_DEFAULT
    close_sels = interaction.get("login_close_selectors") or LOGIN_CLOSE_SELECTORS_DEFAULT
    retries = max(1, int(interaction.get("max_dismiss_retries", 3)))
    handled = False

    js_find = """(sels) => {
        for (const s of sels) {
            let el = null;
            try { el = document.querySelector(s); } catch (e) { continue; }
            if (!el) continue;
            const r = el.getBoundingClientRect ? el.getBoundingClientRect() : null;
            if (r && r.width > 120 && r.height > 120) {
                return {sel: s, text: (el.innerText || '').trim().slice(0, 50)};
            }
        }
        return null;
    }"""
    js_remove = """(sels) => {
        let n = 0;
        for (const s of sels) {
            try {
                document.querySelectorAll(s).forEach((e) => { e.remove(); n++; });
            } catch (e) {}
        }
        // 弹窗常把 body 锁成不可滚动/不可点
        try { document.body.style.overflow = ''; } catch (e) {}
        try { document.documentElement.style.overflow = ''; } catch (e) {}
        try { document.body.style.pointerEvents = ''; } catch (e) {}
        return n;
    }"""

    for i in range(1, retries + 1):
        found = None
        try:
            found = page.evaluate(js_find, overlay_sels)
        except Exception:
            pass
        if not found:
            break
        handled = True
        logger.info(f"[交互] 检测到登录浮层({found['sel']}) "
                    f"「{safe_text(found.get('text'))}」，正在关闭 (第 {i} 次)")

        # 1) ESC
        if interaction.get("send_escape", True):
            try:
                page.keyboard.press("Escape")
            except Exception:
                pass

        # 2) 真实点击关闭 X（force 绕过遮挡）
        clicked = False
        for cs in close_sels:
            try:
                loc = page.locator(cs).first
                if loc.count() > 0:
                    loc.click(timeout=800, force=True)
                    clicked = True
                    logger.info(f"[交互]   已点击关闭按钮 {cs}")
                    break
            except Exception:
                continue

        # 3) 点遮罩外的空白处
        if not clicked:
            try:
                page.mouse.click(8, 8)
            except Exception:
                pass

        # 4) 兜底：直接把浮层节点删掉
        if interaction.get("fallback_remove_overlay", True):
            try:
                n = page.evaluate(js_remove, overlay_sels)
                if n:
                    logger.info(f"[交互]   兜底移除 {n} 个浮层节点并解锁页面滚动")
            except Exception:
                pass

        try:
            page.wait_for_timeout(250)
        except Exception:
            pass

    if handled:
        logger.info("[交互] 登录浮层已处理，播放器可以继续触发")
    return handled


def trigger_playback(page, interaction: dict,
                     logger: logging.Logger) -> bool:
    """主动点一下视频并调 play()：抖音 PC 页不点击就永远不请求真实视频流。"""
    if not interaction.get("click_to_play", True):
        return False
    js_play = """() => {
        const v = document.querySelector('video, xg-video video');
        if (!v) return false;
        try { v.muted = true; v.autoplay = true; } catch (e) {}
        try {
            const p = v.play();
            if (p && typeof p.catch === 'function') p.catch(() => {});
        } catch (e) {}
        try { v.click(); } catch (e) {}
        return true;
    }"""
    ok = False
    try:
        ok = bool(page.evaluate(js_play))
    except Exception:
        pass

    # 再补一次真实鼠标点击（有些播放器只认 trusted click）
    for sel in (interaction.get("play_selectors") or PLAY_TRIGGER_SELECTORS_DEFAULT):
        try:
            loc = page.locator(sel).first
            if loc.count() > 0:
                loc.click(timeout=800, force=True)
                logger.info(f"[交互] 已点击播放目标 {sel}")
                break
        except Exception:
            continue
    else:
        try:
            page.keyboard.press("Space")
        except Exception:
            pass

    wait_ms = int(interaction.get("post_click_wait_ms", 1200))
    if wait_ms > 0:
        try:
            page.wait_for_timeout(wait_ms)
        except Exception:
            pass
    return ok


JS_VIDEO_READY = """(needSrc) => {
    const v = document.querySelector('video, xg-video video');
    if (!v) return false;
    if (!needSrc) return true;
    const src = v.currentSrc || v.src ||
        (v.querySelector && v.querySelector('source') && v.querySelector('source').src) || '';
    return !!src || (typeof v.readyState === 'number' && v.readyState > 0);
}"""

JS_VIDEO_PLAYING = """() => {
    const v = document.querySelector('video, xg-video video');
    if (!v) return false;
    const src = v.currentSrc || v.src || '';
    return !!src && (v.readyState >= 2 || !v.paused || v.currentTime > 0);
}"""


def wait_for_video_element(page, timeout_sec: float, poll_ms: int,
                           require_source: bool,
                           logger: logging.Logger,
                           interaction: Optional[dict] = None,
                           require_playing: bool = False) -> bool:
    """
    等 <video> 元素刷出来：轮询 DOM，元素一出现就主动触发播放
    （关掉登录浮层后不点视频，抖音永远不会去请求 douyinvod 真实流）。
    可要求有 src/currentSrc、以及确实处于播放态。
    刷不出来就等到 timeout，返回 False 让上层继续等待/刷新。
    """
    interaction = interaction or {}
    deadline = time.monotonic() + max(0.0, float(timeout_sec))
    step = max(0.05, poll_ms / 1000.0)
    play_triggered = {"on": False}
    need_play = bool(interaction.get("click_to_play", True)) or require_playing

    while True:
        try:
            if page.evaluate(JS_VIDEO_READY, bool(require_source)):
                if need_play and not play_triggered["on"]:
                    trigger_playback(page, interaction, logger)
                    play_triggered["on"] = True
                if require_playing:
                    try:
                        if not page.evaluate(JS_VIDEO_PLAYING):
                            if time.monotonic() >= deadline:
                                logger.warning("[嗅探]   视频元素已出现但始终未进入播放态，"
                                               "本轮不抓取，继续等待/刷新")
                                return False
                            time.sleep(step)
                            continue
                    except Exception:
                        pass
                return True
        except Exception:
            pass
        if time.monotonic() >= deadline:
            logger.warning(f"[嗅探]   等待视频元素超时({timeout_sec}s)，"
                           "本轮不抓取，继续等待/刷新")
            return False
        time.sleep(step)


def _candidate_from_response(resp) -> Optional[Tuple[str, int, str]]:
    """从单个响应对象提取候选，返回 (url, 真实总长, content_type)；不匹配返回 None。

    抖音播放流常是 206 分片：Content-Length 只是「这一片」的大小，
    Content-Range: bytes 0-1048575/5242880 里的 total 才是完整视频长度。
    用单片长度会让 5MB 的真视频被当成 1MB 小文件，必须取 total。
    """
    try:
        url = resp.url or ""
        if not url or url.startswith("data:"):
            return None
        headers = {}
        try:
            headers = resp.headers or {}
        except Exception:
            pass
        ctype = safe_text(headers.get("content-type", ""))
        clen = headers.get("content-length", "")
        try:
            size = int(clen) if clen else 0
        except ValueError:
            size = 0

        cr = parse_content_range(headers.get("content-range", ""))
        if cr and cr[2] > 0:
            size = max(size, cr[2])   # 完整资源总长

        if VIDEO_MIME.search(ctype) or VIDEO_EXT.search(url):
            return (url, size, ctype)
    except Exception:
        pass
    return None


# ----------------------------- 图文作品（photo）模块 -----------------------------

def photo_cfg(cfg: Optional[dict]) -> dict:
    pc = dict(PHOTO_DEFAULTS)
    if isinstance(cfg, dict) and isinstance(cfg.get("photos"), dict):
        pc.update(cfg["photos"])
    return pc


# DOM 收集 JS：严格对应「浏览器渲染 + DOM 收集」方案。
#   currentSrc 优先于 src —— 懒加载完成后真实加载的地址才在 currentSrc 里；
#   include 命中图片 CDN、exclude 剔除头像与 100x100 缩略图；
#   Set 去重 —— 同一张图在懒加载/预渲染里会出现多次。
PHOTO_DOM_JS_TPL = """() => {
  const include = __INCLUDE__;
  const exclude = __EXCLUDE__;
  const seen = new Set();
  const out = [];
  for (const img of document.querySelectorAll('img')) {
    const src = img.currentSrc || img.src || '';
    if (!src || src.startsWith('data:') || src.startsWith('blob:')) continue;
    const low = src.toLowerCase();
    if (include.length && !include.some(k => low.indexOf(k) >= 0)) continue;
    if (exclude.some(k => low.indexOf(k) >= 0)) continue;
    if (seen.has(src)) continue;
    seen.add(src);
    out.push(src);
  }
  return out;
}"""


def build_photo_dom_js(cfg: Optional[dict]) -> str:
    """把可配置的 include/exclude 关键词编译进页面内 JS。"""
    pc = photo_cfg(cfg)
    inc = [str(x).lower() for x in (pc.get("dom_include") or [])]
    inc += [str(x).lower() for x in (pc.get("dom_extra_include") or [])]
    exc = [str(x).lower() for x in (pc.get("dom_exclude") or [])]
    # 去重且保序
    inc = list(dict.fromkeys(inc))
    exc = list(dict.fromkeys(exc))
    return (PHOTO_DOM_JS_TPL
            .replace("__INCLUDE__", json.dumps(inc, ensure_ascii=False))
            .replace("__EXCLUDE__", json.dumps(exc, ensure_ascii=False)))


def collect_photo_dom_urls(page, dom_order: List[str], cfg: Optional[dict],
                           logger: logging.Logger) -> int:
    """
    一次 DOM 快照：取 <img> 的 currentSrc||src，三重过滤后按页面顺序追加到
    dom_order（跨翻页累积、按 URL 去重）。返回本次新增张数。

    不触发播放 —— 图片作品没有 <video>，也不需要点击播放；只要关掉登录浮层
    并翻页让懒加载把地址写进 currentSrc 即可。
    """
    pc = photo_cfg(cfg)
    if not pc.get("dom_collect", True):
        return 0
    try:
        urls = page.evaluate(build_photo_dom_js(cfg))
    except Exception as e:
        logger.debug(f"[图文][DOM] 快照不可用({e})，本轮跳过")
        return 0
    if not isinstance(urls, list):
        return 0
    seen = set(dom_order)
    added = 0
    for u in urls:
        u = safe_text(u).strip()
        if not u or u in seen:
            continue
        low = u.lower()
        if low.startswith("data:") or low.startswith("blob:"):
            continue
        # 三重过滤之外的现实兜底：p3-pc-sign.douyinpic.com 上也可能挂
        # emoji / logo / 特效素材，复用网络层噪声词表再滤一次。
        # size 传 0 -> 不触发体积门槛，绝不会误杀作品大图。
        if pc.get("dom_extra_noise_filter", True) and \
                is_photo_noise(u, 0, "", cfg):
            continue
        # 与网络层同一个去重口径：同 path 不同签名/CDN 视为同一张
        key = photo_dedup_key(u)
        if any(photo_dedup_key(x) == key for x in dom_order):
            continue
        seen.add(u)
        dom_order.append(u)
        added += 1
    return added


def merge_photo_sources(dom_order: List[str],
                        collector: "OrderedDict[str, dict]",
                        cfg: Optional[dict], logger: logging.Logger) -> List[str]:
    """
    合并两个通道：DOM 成品签名 URL 优先（零 a_bogus 签名成本、可直接 GET），
    网络层 response 监听到的地址作为补充，按 path 去重，保持轮播次序。
    """
    pc = photo_cfg(cfg)
    max_photos = max(1, int(pc.get("max_photos", 50)))
    out: List[str] = []
    # 纯 DOM 通道：网页端接口要 a_bogus 签名，而 <img> 的 currentSrc 是前端 SDK
    # 已经签好名的成品 CDN URL，直接 GET 即可，零签名成本。
    if pc.get("dom_only", False) and dom_order:
        for u in dom_order:
            u = safe_text(u).strip()
            if u and u not in out:
                out.append(u)
        logger.info(f"[图文][DOM only] 只用 <img> 成品签名 URL，共 {len(out[:max_photos])} 张，"
                    "已排除网络层 response 兜底")
        return out[:max_photos]
    keys = set()

    def push(u: str) -> None:
        u = safe_text(u).strip()
        if not u:
            return
        k = photo_dedup_key(u)
        if k in keys:
            return
        keys.add(k)
        out.append(u)

    if pc.get("dom_priority", True):
        for u in dom_order:
            push(u)
    if pc.get("dom_allow_network_fallback", True) or not dom_order:
        items = [v for v in collector.values() if is_photo_cdn(v["url"])]
        if not items:
            items = list(collector.values())
        items.sort(key=lambda x: x["seq"])
        for v in items:
            push(v["url"])
    if not pc.get("dom_priority", True):
        for u in dom_order:
            push(u)
    logger.info(f"[图文] 来源合并：DOM {len(dom_order)} 张 / "
                f"网络监听 {len(collector)} 条 -> 最终 {len(out[:max_photos])} 张"
                + ("（DOM 优先）" if pc.get("dom_priority", True) else "（网络优先）"))
    return out[:max_photos]


def _photo_candidate_from_response(resp) -> Optional[Tuple[str, int, str]]:
    """从响应里提取图片候选 (url, size, ctype)；视频/文本/HTML 一律不收。"""
    try:
        url = resp.url or ""
        if not url or url.startswith("data:") or url.startswith("blob:"):
            return None
        try:
            headers = resp.headers or {}
        except Exception:
            headers = {}
        ctype = safe_text(headers.get("content-type", ""))
        clen = headers.get("content-length", "")
        try:
            size = int(clen) if clen else 0
        except ValueError:
            size = 0
        cr = parse_content_range(headers.get("content-range", ""))
        if cr and cr[2] > 0:
            size = max(size, cr[2])
        if PHOTO_MIME.search(ctype) or PHOTO_EXT.search(url):
            return (url, size, ctype)
    except Exception:
        pass
    return None


def photo_dedup_key(url: str) -> str:
    """同一张图常有 p3/p6 多个 CDN 域名或不同签名，path 相同即视为同一张。"""
    try:
        u = urlsplit(safe_text(url))
        return (u.path or u.netloc or url).rstrip("/")
    except Exception:
        return safe_text(url)


def is_photo_noise(url: str, size: int, ctype: str, cfg: Optional[dict]) -> bool:
    pc = photo_cfg(cfg)
    low = safe_text(url).lower()
    if "svg" in safe_text(ctype).lower() or low.endswith(".svg"):
        return True
    for kw in PHOTO_NOISE_KEYWORDS:
        if kw in low:
            return True
    min_bytes = int(float(pc.get("min_photo_kb", 20)) * 1024)
    if min_bytes > 0 and size > 0 and size < min_bytes:
        return True          # chunked(size=0) 不据此误杀，留给下载阶段复核
    return False


def is_photo_cdn(url: str) -> bool:
    low = safe_text(url).lower()
    return any(kw in low for kw in PHOTO_CDN_KEYWORDS)


def collect_photo_response(resp, collector: "OrderedDict[str, dict]",
                           cfg: Optional[dict], logger: logging.Logger) -> None:
    """page.on('response') 回调：整个页面生命周期持续收集，跨刷新去重。"""
    c = _photo_candidate_from_response(resp)
    if not c:
        return
    url, size, ctype = c
    if is_photo_noise(url, size, ctype, cfg):
        return
    key = photo_dedup_key(url)
    old = collector.get(key)
    if old is None:
        collector[key] = {"url": url, "size": size, "ctype": ctype,
                          "seq": len(collector)}
    elif size > old["size"]:
        old["url"], old["size"], old["ctype"] = url, size, ctype


def detect_photo_post(page, real_url: str, cfg: Optional[dict],
                      logger: logging.Logger) -> Optional[bool]:
    """
    判定当前页是不是图文作品。返回 True=图文 / False=视频 / None=不确定。
    抖音图文页 URL 常是 /note/<id>，且 DOM 里有一组 douyinpic 大图、没有
    就绪的 <video>；视频页反之。不确定时交给视频嗅探，失败再兜底图片。
    """
    try:
        path = urlsplit(safe_text(real_url)).path.lower()
    except Exception:
        path = ""
    if any(x in path for x in ("/note/", "/slides/", "/gallery/", "/photo/")):
        return True
    try:
        # 用与 DOM 收集同一套三重过滤，避免把 avatar / 100x100 缩略图算成作品图而误判
        pc = photo_cfg(cfg)
        inc = [str(x).lower() for x in (pc.get("dom_include") or [])]
        inc += [str(x).lower() for x in (pc.get("dom_extra_include") or [])]
        exc = [str(x).lower() for x in (pc.get("dom_exclude") or [])]
        js = """() => {
            const include = """ + json.dumps(inc, ensure_ascii=False) + """;
            const exclude = """ + json.dumps(exc, ensure_ascii=False) + """;
            const imgs = Array.from(document.querySelectorAll('img'));
            const big = imgs.filter(i => {
                const s = (i.currentSrc || i.src || '').toLowerCase();
                if (!s || s.startsWith('data:') || s.startsWith('blob:')) return false;
                if (include.length && !include.some(k => s.indexOf(k) >= 0)) return false;
                if (exclude.some(k => s.indexOf(k) >= 0)) return false;
                return true;
            });
            const v = document.querySelector('video');
            // 只要有 <video> 元素就按视频作品处理：视频页的封面大图也常来自
            // douyinpic，只靠「大图数量 + 未就绪」会把刚加载的视频页误判成图文。
            const hasVideo = !!v;
            const vOk = !!(v && (v.currentSrc || v.readyState >= 2 || !v.paused));
            const txt = (document.body ? document.body.innerText : '') || '';
            const note = /图文|图集|张图片|图片模式|\d+\s*\/\s*\d+/.test(txt.slice(0, 600));
            return {n: big.length, hasVideo: hasVideo, vOk: vOk,
                    note: note, p: location.pathname};
        }"""
        info = page.evaluate(js)
    except Exception as e:
        logger.debug(f"[图文] DOM 判定不可用({e})，交给视频嗅探")
        return None
    if not isinstance(info, dict):
        return None
    n = int(info.get("n") or 0)
    has_video = bool(info.get("hasVideo", info.get("vOk")))
    v_ok = bool(info.get("vOk"))
    # 视频页优先：即使封面也是 douyinpic 大图，只要有 <video> 就不走图文分支
    if has_video:
        return False
    if n >= 1:
        return True                  # 无 video + 有作品大图 = 图文
    if v_ok:
        return False
    if info.get("note"):
        return True
    return None                      # 页面还没渲染完，交给视频嗅探 + 兜底


def advance_photo_carousel(page, cfg: Optional[dict], logger: logging.Logger) -> None:
    """翻一页图集，触发懒加载的图片请求。选择器都失效时用键盘兜底。"""
    clicked = False
    for sel in PHOTO_NEXT_SELECTORS:
        try:
            el = page.query_selector(sel)
            if el:
                el.click(timeout=1200)
                clicked = True
                break
        except Exception:
            continue
    if not clicked:
        try:
            page.keyboard.press("ArrowRight")
        except Exception:
            pass


def sniff_photo_urls(page, collector: "OrderedDict[str, dict]",
                     cfg: Optional[dict], logger: logging.Logger,
                     interaction: Optional[dict] = None,
                     dom_order: Optional[List[str]] = None) -> List[str]:
    """
    图文作品：关浮层 -> 主动翻页触发懒加载 -> 每轮做 DOM 快照 -> 合并输出。
    图片不需要触发播放（没有 <video>），只要翻页让懒加载把签名地址写进
    currentSrc。DOM 是前端 SDK 已签好名的成品 CDN URL，直接 GET 即可，
    无需调用 aweme/detail（那要 a_bogus 签名）。
    """
    pc = photo_cfg(cfg)
    interaction = interaction or {}
    dom_order = dom_order if dom_order is not None else []
    # 只关浮层，绝不 trigger_playback：图文作品没有播放器
    dismiss_login_overlay(page, interaction, logger)
    logger.info("[图文] 图片无需触发播放；只关登录浮层 + 翻页触发懒加载，"
                "从 <img> 的 currentSrc 取已签名成品 URL"
                + ("（dom_only：不混入网络层地址）"
                   if pc.get("dom_only", False) else ""))
    steps = max(1, int(pc.get("carousel_steps", 24)))
    wait = max(0.05, int(pc.get("carousel_wait_ms", 400)) / 1000.0)
    stop_after = max(1, int(pc.get("carousel_no_growth_stop", 3)))
    max_photos = max(1, int(pc.get("max_photos", 50)))
    no_growth = 0
    dom_before = 0
    for step in range(1, steps + 1):
        before = len(collector)
        dom_before = len(dom_order)
        advance_photo_carousel(page, cfg, logger)
        time.sleep(wait)
        try:
            page.wait_for_load_state("networkidle", timeout=1500)
        except Exception:
            pass
        # 关键：每翻一页都做一次 DOM 快照。轮播只渲染当前/相邻几张，
        # 只在最后一刻收集会把前面翻过的图全漏掉。
        dom_gain = 0
        if pc.get("dom_collect", True) and pc.get("dom_snapshot_each_step", True):
            dom_gain = collect_photo_dom_urls(page, dom_order, cfg, logger)
        grown = (len(collector) - before) + dom_gain
        if grown <= 0:
            no_growth += 1
        else:
            no_growth = 0
        logger.info(f"[图文] 翻页 {step}/{steps}：DOM {len(dom_order)} 张"
                    f"（本轮 +{len(dom_order) - dom_before}） / "
                    f"网络监听 {len(collector)} 条（本轮 +{len(collector) - before}）")
        if max(len(collector), len(dom_order)) >= max_photos:
            break
        if max(len(collector), len(dom_order)) > 0 and no_growth >= stop_after:
            logger.info("[图文] 连续翻页无新增，判定图集已加载完")
            break

    if pc.get("dom_collect", True) and pc.get("dom_final_snapshot", True):
        final_gain = collect_photo_dom_urls(page, dom_order, cfg, logger)
        if final_gain:
            logger.info(f"[图文] 收尾 DOM 快照补到 {final_gain} 张")

    urls = merge_photo_sources(dom_order, collector, cfg, logger)
    if urls:
        logger.info(f"[图文] 共识别到 {len(urls)} 张作品大图"
                    "（Set 去重、已滤 avatar/100x100/头像UI）")
        for i, u in enumerate(urls[:5], 1):
            logger.info(f"[图文]   {i}. {short_url_for_log(u)}")
        if len(urls) > 5:
            logger.info(f"[图文]   ... 其余 {len(urls) - 5} 张略")
    return urls


def verify_image_bytes(data: bytes, ctype: str = "",
                       cfg: Optional[dict] = None) -> Tuple[bool, str, str]:
    """图片完整性：魔数 + 结束标记 + 拒绝 HTML。返回 (ok, ext, reason)。"""
    pc = photo_cfg(cfg)
    if not data:
        return False, "", "空响应"
    if pc.get("reject_html", True):
        head = data[:512].lstrip().lower()
        if head.startswith((b"<!doctype", b"<html", b"<script", b"<?xml")) or \
                b"<html" in head:
            return False, "", "拿到的是 HTML 错误页/登录页，不是图片"
    if not pc.get("verify", True):
        return True, "jpg", "校验已关闭"
    if data.startswith(b"\xff\xd8\xff"):
        tail = data.rstrip(b"\x00\r\n \t")
        if not tail.endswith(b"\xff\xd9"):
            return False, "jpg", "JPEG 缺少 EOI(FFD9) 结束标记，图片被截断"
        return True, "jpg", "JPEG 完整"
    if data.startswith(b"\x89PNG\r\n\x1a\n"):
        if b"IEND" not in data[-16:]:
            return False, "png", "PNG 缺少 IEND 结束块，图片被截断"
        return True, "png", "PNG 完整"
    if data.startswith(b"RIFF") and len(data) >= 12 and data[8:12] == b"WEBP":
        declared = int.from_bytes(data[4:8], "little") + 8
        if declared > len(data):
            return False, "webp", f"WebP RIFF 声明 {declared} 字节但实际 {len(data)}"
        return True, "webp", "WebP 完整"
    if data[:3] in (b"GIF",) and len(data) >= 6 and data[:6] in (b"GIF87a", b"GIF89a"):
        if not data.rstrip(b"\x00").endswith(b"\x3b"):
            return False, "gif", "GIF 缺少结束符 0x3B"
        return True, "gif", "GIF 完整"
    if len(data) >= 12 and data[4:8] == b"ftyp" and \
            data[8:12] in (b"heic", b"heix", b"hevc", b"mif1", b"avif"):
        return True, "heic", "HEIF/AVIF 容器头有效"
    low = safe_text(ctype).lower()
    if "jpeg" in low or "jpg" in low:
        return False, "jpg", "声明 JPEG 但魔数不匹配"
    if "png" in low:
        return False, "png", "声明 PNG 但魔数不匹配"
    return False, "", "未知图片格式（既非 JPEG/PNG/WebP/GIF/HEIF）"


def quick_check_photo(path: str, cfg: Optional[dict]) -> Tuple[str, int, str]:
    """已存在图片的快速体检：complete / partial / missing。"""
    if not os.path.exists(path):
        return "missing", 0, ""
    try:
        size = os.path.getsize(path)
        with open(path, "rb") as f:
            data = f.read()
    except OSError as e:
        return "partial", 0, str(e)
    ok, ext, why = verify_image_bytes(data, "", cfg)
    return ("complete", size, "") if ok else ("partial", size, why)


def fetch_photo_bytes(url: str, headers: dict, cfg: Optional[dict],
                      logger: logging.Logger) -> Tuple[bool, bytes, str, str]:
    """下载单张图（跟随重定向），返回 (ok, data, ext, reason)。"""
    try:
        opener, handler = build_download_opener(cfg, logger)
        req = urllib.request.Request(url, headers=dict(headers or {}))
        with opener.open(req, timeout=int(download_cfg(cfg).get("timeout_sec", 60))) as r:
            data = r.read()
            ctype = safe_text(r.headers.get("Content-Type", ""))
            log_redirect_chain(logger, url, handler, r.geturl())
        ok, ext, why = verify_image_bytes(data, ctype, cfg)
        return ok, data, ext, why
    except Exception as e:
        return False, b"", "", str(e)


def download_one_photo(idx: int, url: str, dest_base: str,
                       cfg: Optional[dict], headers: dict,
                       logger: logging.Logger) -> Tuple[bool, Optional[str]]:
    """单张落盘：已完整 SKIP / 失败固定短延迟重试 / .part 原子 rename。"""
    pc = photo_cfg(cfg)
    retries = max(1, int((cfg or {}).get("retry", 3)))
    delay = float(download_cfg(cfg).get("fixed_retry_delay_sec", 1.0))
    # 先用 URL 后缀猜一个临时目标，下载后按真实魔数校正扩展名
    guess = "jpg"
    m = PHOTO_EXT.search(url.lower())
    if m:
        guess = m.group(1).replace("jpeg", "jpg")
    candidate = f"{dest_base}_{idx:02d}"
    existing = glob.glob(candidate + ".*")
    existing = [p for p in existing if not p.endswith(".part")]
    if existing:
        st, sz, why = quick_check_photo(existing[0], cfg)
        if st == "complete":
            logger.info(f"[图文] 第 {idx} 张已完整，跳过: {existing[0]}")
            return True, existing[0]
        for p in existing:
            try: os.remove(p)
            except OSError: pass

    for attempt in range(1, retries + 1):
        ok, data, ext, why = fetch_photo_bytes(url, headers, cfg, logger)
        if ok and data:
            suffix = ext or guess
            dest = f"{candidate}.{suffix}"
            part = dest + ".part"
            try:
                with open(part, "wb") as f:
                    f.write(data)
                os.replace(part, dest)
                logger.info(f"[图文] 第 {idx} 张保存: {dest} "
                            f"({len(data)/1024:.1f} KB / {why})")
                return True, dest
            except OSError as e:
                try:
                    if os.path.exists(part): os.remove(part)
                except OSError: pass
                why = str(e)
        logger.warning(f"[图文] 第 {idx} 张第 {attempt}/{retries} 次失败: {why}")
        if attempt < retries:
            time.sleep(delay)          # 固定短延迟，不做指数退避
    logger.error(f"[图文] 第 {idx} 张最终失败（未产出半截图片，.part 已清理）")
    return False, None


def merge_photos(paths: List[str], out_path: str, mode: str,
                 cfg: Optional[dict], logger: logging.Logger) -> Tuple[bool, str]:
    """
    合并图集：long=垂直长图 / pdf=多页 PDF / video=幻灯片 MP4。
    任何一步失败都返回 False 并清理半成品，绝不交付损坏文件。
    """
    pc = photo_cfg(cfg)
    mode = (mode or "none").lower()
    paths = [p for p in paths if p and os.path.exists(p)]
    if not paths:
        return False, "没有可合并的图片"
    try:
        if mode == "long":
            from PIL import Image
            imgs = []
            for p in paths:
                with Image.open(p) as im:
                    imgs.append(im.convert("RGB"))
            w = int(pc.get("merge_long_width", 0)) or max(i.width for i in imgs)
            resized = []
            for im in imgs:
                if im.width != w:
                    h = round(im.height * w / im.width)
                    im = im.resize((w, max(1, h)), Image.LANCZOS)
                resized.append(im)
            total_h = sum(i.height for i in resized)
            canvas = Image.new("RGB", (w, total_h), (255, 255, 255))
            y = 0
            for im in resized:
                canvas.paste(im, (0, y)); y += im.height
            canvas.save(out_path, "JPEG", quality=92)
            logger.info(f"[图文][合并] 竖拼长图: {out_path} ({w}x{total_h})")
        elif mode == "pdf":
            from PIL import Image
            imgs = []
            for p in paths:
                with Image.open(p) as im:
                    imgs.append(im.convert("RGB"))
            imgs[0].save(out_path, "PDF", resolution=100.0,
                         save_all=True, append_images=imgs[1:])
            logger.info(f"[图文][合并] 多页 PDF: {out_path} ({len(imgs)} 页)")
        elif mode == "video":
            import shutil, subprocess, tempfile
            exe = shutil.which("ffmpeg")
            if not exe:
                return False, "未安装 ffmpeg，无法合并为幻灯片视频"
            from PIL import Image, ImageOps
            W = int(pc.get("merge_video_width", 1280))
            H = int(pc.get("merge_video_height", 720))
            dur = max(0.2, float(pc.get("merge_video_seconds", 3.0)))
            fps = max(1, int(pc.get("merge_video_fps", 25)))
            tmpdir = tempfile.mkdtemp(prefix="douyin_photo_video_")
            try:
                frames = []
                for i, p in enumerate(paths, 1):
                    with Image.open(p) as im:
                        frame = ImageOps.fit(im.convert("RGB"), (W, H),
                                            Image.LANCZOS)
                    fp = os.path.join(tmpdir, f"f_{i:03d}.jpg")
                    frame.save(fp, "JPEG", quality=90)
                    frames.append(fp)
                lst = os.path.join(tmpdir, "list.txt")
                with io.open(lst, "w", encoding="utf-8") as f:
                    for fp in frames:
                        f.write(f"file '{fp}'\nduration {dur}\n")
                    f.write(f"file '{frames[-1]}'\n")   # concat demuxer 末帧要求
                r = subprocess.run(
                    [exe, "-loglevel", "error", "-y", "-f", "concat",
                     "-safe", "0", "-i", lst, "-vsync", "vfr",
                     "-r", str(fps), "-c:v", "libx264", "-preset", "ultrafast",
                     "-pix_fmt", "yuv420p", "-movflags", "+faststart", out_path],
                    capture_output=True, timeout=300)
                if r.returncode != 0:
                    return False, "ffmpeg 失败: " + safe_text(r.stderr)[:200]
                logger.info(f"[图文][合并] 幻灯片 MP4: {out_path} "
                            f"({len(frames)} 张 × {dur}s, {W}x{H}@{fps})")
            finally:
                import shutil as _sh
                _sh.rmtree(tmpdir, ignore_errors=True)
        else:
            return False, f"未知合并模式: {mode}"
        if not os.path.exists(out_path) or os.path.getsize(out_path) < 64:
            return False, "合并产物为空或过小"
        with open(out_path, "rb") as f:
            head = f.read(16)
        magic_ok = (head.startswith(b"%PDF") or head.startswith(b"\xff\xd8\xff")
                    or head.startswith(b"\x89PNG") or head[4:8] == b"ftyp")
        if not magic_ok:
            try: os.remove(out_path)
            except OSError: pass
            return False, "合并产物文件头不合法"
        return True, "合并完成"
    except Exception as e:
        try:
            if os.path.exists(out_path): os.remove(out_path)
        except OSError: pass
        return False, f"合并异常: {e}"


def emit_file_to_stdout(path: str, logger: logging.Logger,
                        cfg: Optional[dict]) -> bool:
    """把「已校验」的单个合并文件写到 stdout；不合法则 0 字节。"""
    try:
        size = os.path.getsize(path)
        with open(path, "rb") as f:
            head = f.read(16)
        if size < 64 or not (head.startswith(b"%PDF") or
                             head.startswith(b"\xff\xd8\xff") or
                             head.startswith(b"\x89PNG") or
                             head[4:8] == b"ftyp"):
            logger.error("[图文][标准输出] 合并产物文件头不合法，stdout 写出 0 字节")
            return False
        out = sys.stdout.buffer
        sent = False
        sc = speed_cfg(cfg)
        if sc.get("enabled", True) and sc.get("sendfile_stdout", True) and \
                hasattr(out, "fileno"):
            try:
                with open(path, "rb") as src:
                    n = os.sendfile(out.fileno(), src.fileno(), 0, size)
                sent = (n == size)
            except (OSError, AttributeError, ValueError, TypeError):
                sent = False
        if not sent:
            with open(path, "rb") as f:
                while True:
                    chunk = f.read(1024 * 256)
                    if not chunk: break
                    out.write(chunk)
            out.flush()
        logger.info(f"[图文][标准输出] 已写出 {size/1024/1024:.2f} MB（单文件，校验通过）")
        return True
    except Exception as e:
        logger.error(f"[图文][标准输出] 写出失败: {e}；本次不保证 stdout 完整性")
        return False


def deliver_photos(job: dict, logger: logging.Logger) -> bool:
    """图文 job 的完整交付：逐张下载 -> 可选合并 -> 落盘或 stdout。"""
    cfg = job["cfg"]
    pc = photo_cfg(cfg)
    urls = job.get("photo_urls") or []
    if not urls:
        logger.error("[图文] 未识别到任何作品图片")
        return False
    stdout_mode = bool(cfg.get("stdout_mode"))
    mode = str(pc.get("merge", "none")).lower()
    if stdout_mode and (mode == "none" and pc.get("stdout_requires_merge", True)):
        logger.error("[图文] 图文作品是多个文件，默认 stdout 是单一字节流，"
                     "直接拼接会得到不可读文件。请改用 -d DIR 逐张落盘，"
                     "或加 --merge-photos long|pdf|video 合并成单文件后输出到 stdout")
        return False
    if cfg.get("output_file") and not stdout_mode:
        logger.error("[图文] 图文作品请用 -d DIR 指定输出目录（-o 单文件只适用于视频）")
        return False

    out_dir = Path(cfg["download_dir"])
    out_dir.mkdir(parents=True, exist_ok=True)
    base_name = job.get("base") or f"douyin_photos_{job.get('aweme_id') or 'x'}"
    dest_base = str(out_dir / base_name)
    headers = job.get("headers") or {}
    n = len(urls)
    logger.info(f"[图文] 开始下载 {n} 张（并发 {int(pc.get('parallel', 4))}）")

    results: List[Tuple[int, bool, Optional[str]]] = []
    workers = max(1, min(int(pc.get("parallel", 4)), n))
    if workers == 1:
        for i, u in enumerate(urls, 1):
            ok, p = download_one_photo(i, u, dest_base, cfg, headers, logger)
            results.append((i, ok, p))
    else:
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            futs = {ex.submit(download_one_photo, i, u, dest_base, cfg,
                              headers, logger): i
                    for i, u in enumerate(urls, 1)}
            for f in concurrent.futures.as_completed(futs):
                i = futs[f]
                try:
                    ok, p = f.result()
                    results.append((i, ok, p))
                except Exception as e:
                    logger.error(f"[图文] 第 {i} 张线程异常: {e}")
                    results.append((i, False, None))
    results.sort()
    paths = [p for _i, ok, p in results if ok and p]
    failed = [i for i, ok, _p in results if not ok]
    if failed:
        logger.error(f"[图文] {len(failed)} 张下载失败（序号 {failed}），"
                     "本次判定为失败；已成功的图片保留，重跑会 SKIP")
        return False
    logger.info(f"[图文] {len(paths)}/{n} 张全部完整")

    if mode == "none":
        return True
    ext = {"long": "jpg", "pdf": "pdf", "video": "mp4"}.get(mode)
    if not ext:
        logger.error(f"[图文] 未知合并模式 {mode!r}，仅输出逐张原图")
        return False
    merged = f"{dest_base}_merged.{ext}"
    ok, why = merge_photos(paths, merged, mode, cfg, logger)
    if not ok:
        logger.error(f"[图文] 合并失败: {why}")
        return False
    if stdout_mode:
        return emit_file_to_stdout(merged, logger, cfg)
    if not pc.get("keep_individual", True):
        for p in paths:
            try: os.remove(p)
            except OSError: pass
        logger.info("[图文] keep_individual=false，已清理逐张原图")
    return True


# ------------------------- stdin -> photo list --------------------------------
# 图片 CDN 成品直链的 host 特征（作品页/short link 不在其中，靠 host 判定最稳）
PHOTO_CDN_HOST_KEYS = ("douyinpic", "byteimg", "bytecdn", "pstatp",
                       "pgc-image", "imagex", "tos-cn")
# 抠图片 URL：排除空白、引号、CJK/全角字符。分享文案里 URL 后面常紧跟中文
# （"链接https://p3.../a.jpeg复制打开抖音"），旧正则会把中文吞进 URL 导致失效。
PHOTO_URL_TOKEN = re.compile(
    r"https?://[^\s<>\"'`\u3000-\u303f\u4e00-\u9fff\uff00-\uffef]+", re.I)
PHOTO_URL_TAIL = ".,;:!?)]}》」』\"'`"


def is_direct_photo_url(u: str) -> bool:
    """判定一行 stdin 是不是「图片 CDN 成品直链」，而不是作品页链接。"""
    low = safe_text(u).strip().lower()
    if not low.startswith(("http://", "https://")):
        return False
    try:
        host = (urlsplit(low).netloc or "").lower()
    except Exception:
        return False
    # douyin.com 作品页 / v.douyin.com 短链 / douyinvod 视频流都不算图片直链
    if any(x in host for x in ("v.douyin.com", "douyin.com", "iesdouyin.com",
                               "douyinvod.com")):
        return False
    if any(k in host for k in PHOTO_CDN_HOST_KEYS):
        return True
    return bool(PHOTO_EXT.search(low))


def extract_photo_url_lines(text: str) -> List[str]:
    """从 stdin/位置参数文本里抠出图片直链清单，按出现顺序去重。

    支持：每行一个 / \0 分隔（--photo-list-format null 可直接回灌）/
    一行里多个 URL / 分享文案里内嵌的直链（中文尾巴与抖音口令不会混进 URL）；
    "#" 开头的分组注释整行跳过。
    """
    out = []
    for raw in re.split(r"[\r\n\x00]+", safe_text(text)):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        for u in (PHOTO_URL_TOKEN.findall(line) or [line]):
            u = u.rstrip(PHOTO_URL_TAIL)
            if is_direct_photo_url(u):
                out.append(u)
    return list(dict.fromkeys(out))


def extract_photo_url_groups(text: str) -> List[Tuple[str, List[str]]]:
    """按 `# 作品` 注释行分组；--photo-list 多作品输出可直接回读下载。

    普通清单（无分组行）返回单个 ("", [...])；每组内 URL 保序去重。
    """
    groups: List[Tuple[str, List[str]]] = []
    label = ""
    buf: List[str] = []
    for raw in re.split(r"[\r\n\x00]+", safe_text(text)):
        line = raw.strip()
        if not line:
            continue
        if line.startswith("#"):
            if buf:
                groups.append((label, list(dict.fromkeys(buf))))
                buf = []
            label = line.lstrip("#").strip()
            continue
        for u in (PHOTO_URL_TOKEN.findall(line) or [line]):
            u = u.rstrip(PHOTO_URL_TAIL)
            if is_direct_photo_url(u):
                buf.append(u)
    if buf:
        groups.append((label, list(dict.fromkeys(buf))))
    return groups


def resolve_photo_list(urls: List[str], cfg: dict,
                       logger: logging.Logger) -> List[Tuple[str, List[str]]]:
    """作品链接 -> [(作品URL, [图片成品URL...])]；只解析不下载。"""
    results: List[Tuple[str, List[str]]] = []
    with sync_playwright() as pw:
        browser = _launch_browser(pw, cfg, logger)
        try:
            for u in urls:
                context = None
                photos: List[str] = []
                try:
                    context = browser.new_context(**spoofed_context_kwargs(cfg))
                    inject_cookies(context, cfg, logger)
                    if spoof_cfg(cfg).get("force_navigator"):
                        context.add_init_script(build_client_init_script(cfg))
                    page = context.new_page()
                    page.set_default_timeout(cfg["timeout_ms"])
                    collector: "OrderedDict[str, dict]" = OrderedDict()
                    page.on("response",
                            lambda r: collect_photo_response(r, collector, cfg, logger))
                    real = follow_browser_redirects(page, u, cfg, logger)
                    if not real:
                        logger.error(f"[photo-list] 打开失败: {u}")
                    else:
                        verdict = detect_photo_post(page, real, cfg, logger)
                        if verdict is False:
                            # 视频页的封面大图也常来自 douyinpic，不能混进图集清单
                            logger.warning(f"[photo-list] {u} 判定为视频作品"
                                           "（有 <video> 元素），跳过图集清单")
                        else:
                            dom: List[str] = []
                            photos = sniff_photo_urls(
                                page, collector, cfg, logger,
                                cfg.get("interaction", {}), dom_order=dom)
                            logger.info(f"[photo-list] {u} -> {len(photos)} 张图片 URL")
                except Exception as e:
                    logger.error(f"[photo-list] 解析失败 {u}: {e}")
                finally:
                    if context:
                        try:
                            context.close()
                        except Exception:
                            pass
                results.append((u, photos))
        finally:
            try:
                browser.close()
            except Exception:
                pass
    return results


def open_photo_list_sink(args, logger):
    """清单写到 -o PATH（文本）或 stdout；默认 stdout。"""
    if args.output and args.output != "-":
        p = Path(args.output)
        if str(p.parent) not in ("", "."):
            p.parent.mkdir(parents=True, exist_ok=True)
        logger.info(f"[photo-list] 清单写入文件: {args.output}")
        return io.open(args.output, "w", encoding="utf-8",
                       errors="replace", newline="\n")
    return sys.stdout


def close_photo_list_sink(sink, args) -> None:
    if sink is not sys.stdout:
        try:
            sink.close()
        except Exception:
            pass


def emit_photo_list(results, fmt: str, sink, logger) -> int:
    """把清单写进文本流，返回有图片 URL 的作品数。"""
    fmt = (fmt or "plain").lower()
    if fmt == "json":
        json.dump([{"work": w, "photos": p} for w, p in results],
                  sink, ensure_ascii=False, indent=2)
        sink.write("\n")
    elif fmt == "null":
        for _w, ps in results:
            for u in ps:
                sink.write(u + "\0")
    else:
        for w, ps in results:
            if len(results) > 1:
                sink.write(f"# {w}\n")
            for u in ps:
                sink.write(u + "\n")
    sink.flush()
    return sum(1 for _w, ps in results if ps)


def dry_run_photo_url_list(photo_urls: List[str], cfg: dict,
                           logger: logging.Logger, merge: str = "none") -> None:
    """直链清单的 dry-run：0 网络请求、0 文件写入、stdout 0 字节。"""
    pc = photo_cfg(cfg)
    base = str(cfg.get("photo_list_base") or "photo_list")
    mode = (merge or "none").lower()
    logger.info("========== DRY RUN [photo-list]：只列出计划，不下载 / 不写文件 ==========")
    logger.info(f"图片直链: {len(photo_urls)} 张 | 并发 {int(pc.get('parallel', 4))} | "
                f"合并模式={mode} | 文件名前缀={base}")
    for i, u in enumerate(photo_urls[:5], 1):
        logger.info(f"  [{i}] {short_url_for_log(u)}")
    if len(photo_urls) > 5:
        logger.info(f"  ... 其余 {len(photo_urls) - 5} 张略")
    if mode == "none":
        logger.info(f"计划：逐张 GET + 魔数校验 -> "
                    f"{cfg['download_dir']}/{base}_01.jpg ... "
                    f"（已完整 SKIP / 截断或 HTML 错误页拒绝）")
    else:
        logger.info(f"计划：逐张 GET 校验后合并为单个 "
                    f"{'长图' if mode == 'long' else '多页PDF' if mode == 'pdf' else '幻灯片MP4'}"
                    f" -> {base}_merged 文件")
    logger.info("========== DRY RUN [photo-list] 结束：以上均未执行 ==========")


def dry_run_photo_list_report(groups: List[Tuple[str, List[str]]],
                              cfg: dict, logger: logging.Logger) -> None:
    """stdin 图片清单 dry-run：按 `# 作品` 分组报告，0 请求 / 0 写盘 / stdout 0 字节。"""
    total = sum(len(ps) for _w, ps in groups)
    mode = str(photo_cfg(cfg).get("merge", "none")).lower()
    base = str(cfg.get("photo_list_base") or "photo_list")
    logger.info("========== DRY RUN（stdin 图片直链清单）：只列出计划，不下载 ==========")
    logger.info(f"分组数: {len(groups)} | 图片总数: {total} | 合并模式: {mode} | 输出: "
                f"{'stdout 合并单文件' if cfg.get('stdout_mode') and mode != 'none' else '落盘'}")
    logger.info("[photo-list] 跳过浏览器解析（URL 已是前端 SDK 签好名的成品 CDN 地址，"
                "直接 GET，零 a_bogus 成本）；逐张魔数+结束标记校验、已完整 SKIP")
    for gi, (label, ps) in enumerate(groups, 1):
        # label 为空时不能用 safe_filename('')（它会回退成 douyin_video，
        # 与真正下载用的 photo_list 前缀不一致），直接用 base
        b = (safe_filename(label, max_len=60) if label else "") or \
            (base if len(groups) == 1 else f"{base}_{gi:02d}")
        logger.info(f"  [组 {gi}/{len(groups)}] {label or '(无标题)'} -> "
                    f"{len(ps)} 张 / 前缀 {b}")
        for i, u in enumerate(ps[:3], 1):
            logger.info(f"    {i}. {short_url_for_log(u)}")
        if len(ps) > 3:
            logger.info(f"    ... 其余 {len(ps) - 3} 张略")
    if cfg.get("stdout_mode") and mode == "none":
        logger.info("  提示：stdout 单流 + merge=none 时自动改落盘；"
                    "要输出单文件请加 --merge-photos long|pdf|video")
    logger.info("========== DRY RUN 结束：以上均未执行 ==========")


def download_photo_url_list(photo_urls: List[str], cfg: dict,
                            logger: logging.Logger, merge: str = "none",
                            stdout_mode: Optional[bool] = None) -> bool:
    """stdin 直接给图片直链清单 -> 复用图文交付链路并发落盘 / 合并后写 stdout。"""
    cfg = dict(cfg)
    if stdout_mode is None:
        stdout_mode = bool(cfg.get("stdout_mode"))
    pc = dict(photo_cfg(cfg))
    mode = (merge or "none").lower()
    pc["merge"] = mode
    cfg["photos"] = pc
    cfg["output_file"] = None
    # 多张图不能直拼成单一 stdout 字节流；只有合并成单文件才允许写 stdout。
    cfg["stdout_mode"] = bool(stdout_mode and mode != "none")
    headers = build_request_headers(cfg)
    base = str(cfg.get("photo_list_base") or "photo_list")
    job = {"kind": "photos", "photo_urls": photo_urls, "headers": headers,
           "base": base, "title": "", "aweme_id": "", "cfg": cfg}
    if cfg["stdout_mode"]:
        logger.info(f"[photo-list] stdin 图片直链清单：{len(photo_urls)} 张，"
                    f"合并为 {mode} 单文件后写 stdout")
    else:
        logger.info(f"[photo-list] stdin 图片直链清单：{len(photo_urls)} 张，"
                    f"落盘到 {cfg['download_dir']}/{base}_01.jpg ..."
                    + ("（若想输出到 stdout，请加 --merge-photos long|pdf|video）"
                       if stdout_mode else ""))
    return deliver_photos(job, logger)


def sniff_video_source(page, video_select: dict, logger: logging.Logger,
                       redirect_conf: Optional[dict] = None,
                       interaction: Optional[dict] = None,
                       collector: Optional[List[str]] = None) -> Optional[Tuple[str, int, str]]:
    """
    每轮流程：刷新 -> 关掉登录浮层 -> 主动点击播放 -> 等 <video> 就绪 ->
    结算响应 -> 剔除 effectcdn / 哈希噪声 / 小体积假 mp4 / m3u8 -> 挑最大真实视频。
    不点掉「登录后免费畅享高清视频」浮层、不主动点播放，抖音永远不会请求
    douyinvod.com 上的真实作品流，只会加载 0.2MB 的特效素材。
    """
    interaction = interaction or {}
    min_mb = max(0.0, float(video_select.get("min_content_length_mb", 2)))
    min_bytes = int(min_mb * 1024 * 1024)
    # 低于此体积的 mp4 视为占位/探测/坏流，必须刷新
    min_real_mb = max(0.0, float(video_select.get("min_real_video_mb", 0.8)))
    min_real_bytes = int(min_real_mb * 1024 * 1024)
    max_refresh = max(1, int(video_select.get("max_page_refresh", 8)))
    verify = bool(video_select.get("verify_with_head", True))
    prefer_mp4 = bool(video_select.get("prefer_mp4", True))
    head_timeout = int(video_select.get("head_timeout_sec", 15))
    skip_keywords = video_select.get("skip_url_keywords") or NOISE_URL_KEYWORDS
    skip_hash_like = bool(video_select.get("skip_hash_like_urls", True))
    wait_element = bool(video_select.get("wait_video_element", True))
    elem_timeout = float(video_select.get("video_element_timeout_sec", 12))
    elem_poll = int(video_select.get("video_element_poll_ms", 400))
    require_src = bool(video_select.get("require_video_source", False))
    require_playing = bool(interaction.get("require_playing", True))
    real_hosts = interaction.get("prefer_real_cdn_hosts") or REAL_VIDEO_HOST_KEYWORDS

    candidates = {}  # url -> (size, ctype)

    def on_response(resp):
        # 始终收集，避免丢掉「<video> 元素创建前就已发出」的真实视频请求；
        # 不再要求响应头带 Content-Length 或 URL 带 .mp4 —— 抖音真实 CDN
        # 常是 video/mp4 但无扩展名、且用 chunked 不给出长度。
        c = _candidate_from_response(resp)
        if not c:
            return
        url, size, ctype = c
        old = candidates.get(url)
        if old is None or size > old[0]:
            candidates[url] = (size, ctype)

    page.on("response", on_response)

    real_url = page.url
    best = None
    stat = {"no_element": 0, "all_noise": 0, "small_only": 0, "playlist_only": 0}
    for attempt in range(1, max_refresh + 1):
        logger.info(f"[嗅探] 第 {attempt}/{max_refresh} 次刷新 {real_url}")
        candidates.clear()

        if attempt > 1:
            try:
                page.reload(wait_until="domcontentloaded")
                time.sleep(random.uniform(1.2, 2.5))
            except Exception as e:
                logger.warning(f"[嗅探] 刷新失败: {e}")

        # 1) 先关掉登录浮层（不关它，视频永远不播放）
        dismiss_login_overlay(page, interaction, logger)

        # 2) 等 <video> 出现并主动点击播放；刷不出来/没进入播放态就继续刷新
        if wait_element:
            if not wait_for_video_element(page, elem_timeout, elem_poll,
                                          require_src, logger,
                                          interaction=interaction,
                                          require_playing=require_playing):
                stat["no_element"] += 1
                logger.info("[嗅探]   视频未就绪/未播放，本轮不抓取，继续等待/刷新")
                time.sleep(random.uniform(0.8, 1.8))
                continue

        # 3) 结算前再复查一次（SPA 可能把登录浮层重新弹出来挡住播放）
        if dismiss_login_overlay(page, interaction, logger):
            trigger_playback(page, interaction, logger)

        logger.info("[嗅探]   视频已就绪/已触发播放，开始结算本轮响应")
        try:
            page.wait_for_load_state("networkidle", timeout=6000)
        except Exception:
            pass

        # 本轮候选（先过滤干扰链接，再打印，避免日志被噪声淹没）
        raw_items = sorted(candidates.items(), key=lambda kv: kv[1][0], reverse=True)
        items = [(u, (s, c)) for u, (s, c) in raw_items
                 if not is_noise_candidate(u, s, c, skip_keywords,
                                           skip_hash_like, min_real_bytes,
                                           real_hosts)]
        skipped = len(raw_items) - len(items)

        def is_playlist(u, ctype):
            return bool(PLAYLIST_EXT.search(u)) or "mpegurl" in safe_text(ctype).lower()

        def is_real_video(u, ctype):
            """真实视频文件：URL 带 .mp4 等扩展名，或响应明确是 video/*。
            抖音真实 CDN（douyinvod.com）常完全没有扩展名，只能靠 MIME 认。"""
            if is_playlist(u, ctype):
                return False
            return bool(VIDEO_FILE_EXT.search(u)) or \
                "video/" in safe_text(ctype).lower()

        def pick_best(lst):
            """同一批合格候选里，优先真实作品 CDN（douyinvod.com），再挑体积最大。"""
            if not lst:
                return None
            cdn = [x for x in lst if is_real_cdn_host(x[0], real_hosts)]
            pool = cdn or lst
            return max(pool, key=lambda x: x[1])

        # P2：把本轮合格候选 URL 收集起来，供多 CDN 镜像抽样校验
        if collector is not None:
            for u, (sz, ct) in items:
                if is_real_video(u, ct) and (
                        sz >= min_real_bytes or
                        (sz == 0 and is_real_cdn_host(u, real_hosts))):
                    if u not in collector:
                        collector.append(u)
        if not items:
            logger.info("[嗅探]   本轮无有效候选"
                        + (f"（已跳过 {skipped} 条干扰链接："
                           "effectcdn/UI 占位素材、长哈希噪声、小体积异常 mp4）"
                           if skipped else "")
                        + "，继续刷新")
            stat["all_noise"] += 1
            time.sleep(random.uniform(0.8, 1.8))
            continue

        logger.info(f"[嗅探]   本轮候选({len(items)}"
                    + (f"，跳过噪声 {skipped}" if skipped else "") + "):")
        for url, (size, ctype) in items[:5]:
            mb = size / 1024 / 1024 if size else 0
            logger.info(f"[嗅探]     {short_url_for_log(url)}  "
                        f"{mb:.2f}MB  [{safe_text(ctype)}]")

        # 只认真实视频文件；m3u8 是纯文本播放列表，绝不当 mp4
        qualified = [(u, s, c) for u, (s, c) in items
                     if s >= min_bytes and is_real_video(u, c)]
        if qualified:
            # 真实作品 CDN 优先（避免同页更大的广告/推荐视频抢走）
            cdn_qualified = [x for x in qualified
                             if is_real_cdn_host(x[0], real_hosts)]
            if cdn_qualified:
                qualified = cdn_qualified
            elif prefer_mp4:
                mp4_qualified = [x for x in qualified if ".mp4" in x[0].lower()]
                if mp4_qualified:
                    qualified = mp4_qualified
            pick = pick_best(qualified)
        else:
            # 响应头没给体积时，退而求其次挑真实视频文件，交给 HEAD 复核；
            # 真实 CDN + video/* + 无长度 也放行（chunked 常见），
            # 但低于 min_real_video_mb 的一律不收，必须刷新。
            fallback = [(u, s, c) for u, (s, c) in items
                        if is_real_video(u, c) and
                        (s >= min_real_bytes or
                         (s == 0 and is_real_cdn_host(u, real_hosts)))]
            pick = pick_best(fallback)

        small_only = bool(items) and not qualified and not any(
            is_real_video(u, c) and s >= min_real_bytes for u, (s, c) in items)

        if pick:
            url, size, ctype = pick
            cdn_trusted = is_real_cdn_host(url, real_hosts) and is_real_video(url, ctype)
            if verify and size < min_bytes:
                real_size = head_check(url, head_timeout,
                                       {"redirect": redirect_conf}, logger)
                if real_size and real_size >= min_real_bytes:
                    size = real_size
                elif real_size and real_size < min_real_bytes:
                    size = real_size
            if size >= min_real_bytes or (cdn_trusted and size == 0):
                best = (url, size, safe_text(ctype))
                if size == 0:
                    logger.warning("[嗅探]   响应头无 Content-Length 且 HEAD 未复核出长度，"
                                   "按真实作品 CDN 域名放行，下载阶段再校验")
                break
            logger.warning(f"[嗅探]   候选仅 {size / 1024 / 1024:.2f}MB "
                           f"(< {min_real_mb}MB)，属异常 mp4，必须刷新")
        elif small_only:
            stat["small_only"] += 1
            logger.warning(f"[嗅探]   本轮只有 < {min_real_mb}MB 的异常 mp4，"
                           "拒绝选中，必须刷新")
        elif any(is_playlist(u, c) for u, (s, c) in items):
            stat["playlist_only"] += 1
            logger.warning("[嗅探]   本轮只有 m3u8/HLS 播放列表候选，"
                           "拒绝产出假 mp4；继续刷新等待 mp4 流")

        time.sleep(random.uniform(1.0, 2.0))

    if best is None:
        reason = (f"视频元素未刷出 {stat['no_element']} 轮 / "
                  f"全是干扰链接 {stat['all_noise']} 轮 / "
                  f"只有小体积异常 mp4 {stat['small_only']} 轮 / "
                  f"只有 m3u8 {stat['playlist_only']} 轮")
        logger.error(f"[嗅探] 已达最大刷新次数仍无真实视频源（{reason}）。"
                     "常见原因：① 登录浮层没关掉或视频没被点击触发播放"
                     "（抖音不点就永远不请求 douyinvod.com 真实流，只加载 0.2MB 特效素材）；"
                     "② 未登录/验证兜底页（标题为「在抖音记录美好生活…」）。建议："
                     "加 --no-headless 手动登录/过验证码后重试；"
                     "检查 interaction.dismiss_login_overlay / click_to_play 是否被关掉；"
                     "调大 interaction.max_dismiss_retries 与 "
                     "video_select.video_element_timeout_sec / max_page_refresh；"
                     "确认 skip_url_keywords 没有误杀真实 CDN 域名")
    return best


def head_check(url: str, timeout: int = 15, cfg: Optional[dict] = None,
               logger: Optional[logging.Logger] = None) -> Optional[int]:
    """用 HEAD 请求复核真实 Content-Length；强制跟随重定向后取最终响应头。"""
    try:
        opener, handler = build_download_opener(cfg, logger)
        req = urllib.request.Request(url, method="HEAD",
                                     headers=build_request_headers(cfg))
        with opener.open(req, timeout=timeout) as r:
            final_url = r.geturl()
            expected, _cr = response_expected_size(r)
            log_redirect_chain(logger, url, handler, final_url)
            return expected
    except Exception:
        pass
    return None


# ----------------------------- 标题提取 -----------------------------

# 站点通用标题 / 兜底文案，不是作品标题；命中则跳过该选择器继续找
SITE_TITLE_BLACKLIST = (
    "记录美好生活", "抖音 - 记录美好生活", "【抖音】记录美好生活",
    "抖音", "douyin", "抖音短视频", "抖音-记录美好生活",
    "在抖音记录美好生活", "抖音，记录美好生活",
)
SITE_TITLE_KEYWORDS = ("记录美好生活", "发现更多精彩", "抖音官网")
# 抖音未登录/用户页的兜底标题格式，实测可到 40+ 字，不能只靠长度判断：
#   在抖音记录美好生活20261107 - 抖音
#   用户2499460756440在抖音记录美好生活20260830 - 抖音
SITE_TITLE_PATTERNS = [
    re.compile(r"^抖音\s*[-—|,，]?\s*记录美好生活"),
    re.compile(r"^【抖音】\s*记录美好生活"),
    re.compile(r"^用户\d+在抖音记录美好生活"),
    re.compile(r"^在抖音记录美好生活\d*\s*[-—]\s*抖音\s*$"),
]


def _is_site_title(t: str) -> bool:
    low = t.strip().lower()
    if low in {x.lower() for x in SITE_TITLE_BLACKLIST}:
        return True
    if any(p.search(t) for p in SITE_TITLE_PATTERNS):
        return True
    # 含站点关键词且同时带品牌词才算兜底页标题；
    # 「记录美好生活的一天」这类真实作品标题不能被误杀
    if any(k in t for k in SITE_TITLE_KEYWORDS) and ("抖音" in t or "douyin" in low):
        return True
    return False


def get_title(page, logger: logging.Logger) -> str:
    """从页面提取作品标题；过滤站点通用标题，任何字段异常均用 safe_text 兜底。"""
    for sel in ['meta[property="og:title"]', 'meta[name="description"]', "title"]:
        try:
            el = page.query_selector(sel)
            if el:
                raw = el.inner_text() if sel == "title" else el.get_attribute("content")
                t = safe_text(raw).strip()
                if t and not _is_site_title(t):
                    return t
                if t:
                    logger.debug(f"跳过站点通用标题: {t!r}")
        except Exception:
            continue
    return ""


# ----------------------------- aweme_id 提取 -----------------------------

AWEME_ID_PATTERN = re.compile(r"(?:video|note)/(\d{10,})")
META_ITEMID_PATTERN = re.compile(r"(\d{10,})")
# 源码里带键名的 id，比裸长数字可靠得多（裸数字可能是时间戳/埋点/推荐作品 id）
KEYED_ID_PATTERNS = [
    re.compile(r'"aweme_id"\s*:\s*"?(\d{10,})"?'),
    re.compile(r'"awemeId"\s*:\s*"?(\d{10,})"?'),
    re.compile(r'"itemId"\s*:\s*"?(\d{10,})"?'),
    re.compile(r'"item_id"\s*:\s*"?(\d{10,})"?'),
    re.compile(r'"video_id"\s*:\s*"?(\d{10,})"?'),
]


def extract_aweme_id(real_url: str, page, logger: logging.Logger) -> str:
    """
    按可靠度依次提取作品 id（纯数字，≥10 位）：
      1. 真实 URL 路径 /video|note/<id>
      2. meta 标签里的 identifier / item_ids / og:url
      3. 页面源码里带键名的 aweme_id / itemId 等
      4. 以上全失败才启用裸长数字兜底（≥19 位），并打 warning
    仍失败返回空串，调用方回退短链哈希，不影响下载。
    """
    # 1) 真实 URL 路径
    m = AWEME_ID_PATTERN.search(real_url or "")
    if m:
        return m.group(1)

    # 2) meta 标签
    for sel in ['meta[itemprop="identifier"]', 'meta[name="item_ids"]',
                'meta[property="og:url"]']:
        try:
            el = page.query_selector(sel)
            if el:
                raw = el.get_attribute("content") or el.get_attribute("value") or ""
                mm = META_ITEMID_PATTERN.search(raw)
                if mm:
                    return mm.group(1)
        except Exception:
            continue

    try:
        html = safe_text(page.content() or "")
    except Exception:
        html = ""

    # 3) 带键名的上下文
    for pat in KEYED_ID_PATTERNS:
        mm = pat.search(html)
        if mm:
            return mm.group(1)

    # 4) 最后的裸数字兜底：门槛提高到 19 位，并明确告知可能是猜的
    mm = re.search(r"(?<!\d)(\d{19,})(?!\d)", html)
    if mm:
        logger.warning(f"aweme_id 未能从 URL/meta/键名字段确认，"
                       f"使用源码裸长数字兜底(可能是埋点 id): {mm.group(1)}")
        return mm.group(1)

    logger.info("未能提取到 aweme_id，文件名将使用短链哈希兜底")
    return ""




# ------------------------ P0~P3：极速下载引擎 ------------------------

_FINAL_URL_CACHE = {}
_FINAL_URL_LOCK = threading.Lock()
# ffprobe_check 没有 cfg 形参，由 P3 在入口处同步一次（默认轻量）
_FFPROBE_LIGHT = True
# 线性自适应：记录上一次的单位连接速率，只对下一个文件 +1/-1，绝不指数放大
_LAST_SPEED = {"bps": 0.0, "n": 0}
_SPEED_LOCK = threading.Lock()


def adapt_parallel(base: int, maxn: int, enabled: bool) -> int:
    """单连接速率高 -> 线性 +1；低 -> 线性 -1；硬上限 maxn、下限 1。"""
    if not enabled:
        return base
    with _SPEED_LOCK:
        bps, prev = _LAST_SPEED["bps"], _LAST_SPEED["n"]
    if bps <= 0 or prev <= 0:
        return base
    per_conn = bps / prev
    if per_conn > 1_500_000:          # >1.5MB/s per connection
        return min(maxn, base + 1)
    if per_conn < 150_000 and base > 1:
        return max(1, base - 1)
    return base


def sync_ffprobe_light(cfg: Optional[dict]) -> None:
    global _FFPROBE_LIGHT
    sc = speed_cfg(cfg)
    _FFPROBE_LIGHT = bool(sc.get("enabled", True) and sc.get("ffprobe_light", True))


def cached_final_url(url: str, ttl: int) -> Optional[str]:
    """缓存 302 后的 CDN 直连地址，后续分片不再重走跳转链。"""
    if ttl <= 0:
        return None
    with _FINAL_URL_LOCK:
        hit = _FINAL_URL_CACHE.get(url)
        if hit and time.time() - hit[1] < ttl:
            return hit[0]
    return None


def remember_final_url(url: str, final: str, ttl: int) -> None:
    if ttl > 0 and final and final != url:
        with _FINAL_URL_LOCK:
            _FINAL_URL_CACHE[url] = (final, time.time())


class _ConnPool:
    """
    每工作线程一条可复用的 HTTP(S) 连接（thread-local，天然线程安全）。
    sync urllib 每次 open 都新建连接，这里是 P0 的 keep-alive 基础。
    """
    def __init__(self, timeout: int, keep_alive: bool):
        self.timeout = timeout
        self.keep_alive = keep_alive
        self._local = threading.local()
        self.ctx = ssl.create_default_context()
        self.ctx.check_hostname = False
        self.ctx.verify_mode = ssl.CERT_NONE

    def _get(self, scheme: str, host: str, port: int):
        d = getattr(self._local, "conns", None)
        if d is None:
            d = {}; self._local.conns = d
        key = (scheme, host, port)
        c = d.get(key)
        if c is None:
            if scheme == "https":
                c = http.client.HTTPSConnection(host, port, timeout=self.timeout,
                                               context=self.ctx)
            else:
                c = http.client.HTTPConnection(host, port, timeout=self.timeout)
            d[key] = c
        return c

    def drop(self, scheme: str, host: str, port: int):
        d = getattr(self._local, "conns", None) or {}
        c = d.pop((scheme, host, port), None)
        if c:
            try: c.close()
            except Exception: pass

    def close_all(self):
        for c in (getattr(self._local, "conns", None) or {}).values():
            try: c.close()
            except Exception: pass
        self._local.conns = {}


def _split_url(url: str):
    from urllib.parse import urlsplit
    u = urlsplit(url)
    scheme = u.scheme.lower() or "https"
    host = u.hostname or ""
    port = u.port or (443 if scheme == "https" else 80)
    path = u.path or "/"
    if u.query:
        path += "?" + u.query
    return scheme, host, port, path


def _range_request(pool: _ConnPool, url: str, headers: dict,
                   start: int, end: Optional[int],
                   logger: logging.Logger, max_hops: int = 6):
    """
    单块 GET。返回 (status, content_range, body, final_url)。
    自动跟随 3xx 并把最终地址交给上层缓存；不读多余字节。
    """
    cur = url
    for hop in range(max_hops + 1):
        scheme, host, port, path = _split_url(cur)
        req_headers = {k: v for k, v in (headers or {}).items()
                       if str(k).lower() != "range"}
        req_headers["Range"] = (f"bytes={start}-{end}" if end is not None
                                else f"bytes={start}-")
        conn = pool._get(scheme, host, port)
        try:
            conn.request("GET", path, headers=req_headers)
            resp = conn.getresponse()
        except (http.client.HTTPException, OSError):
            # 连接被对端关掉（keep-alive 失效）：重建后只重试一次
            pool.drop(scheme, host, port)
            conn = pool._get(scheme, host, port)
            conn.request("GET", path, headers=req_headers)
            resp = conn.getresponse()
        status = resp.status
        cr = parse_content_range(resp.getheader("Content-Range") or "")
        loc = resp.getheader("Location") or ""
        if 300 <= status < 400 and loc:
            from urllib.parse import urljoin
            body = b""
            try: resp.read(1)
            except Exception: pass
            if not pool.keep_alive:
                pool.drop(scheme, host, port)
            cur = urljoin(cur, loc)
            continue
        if status == 200 and end is not None and start == 0:
            # 服务器忽略 Range：把响应读完丢弃（只留前 4KB 样本），
            # 不把整文件读进内存，也不中途掐断连接让对端收到 RST。
            sample = bytearray()
            while True:
                c = resp.read(65536)
                if not c:
                    break
                if len(sample) < 4096:
                    sample.extend(c[:4096 - len(sample)])
            body = bytes(sample)
            return status, cr, body, cur
        body = resp.read()
        if not pool.keep_alive:
            pool.drop(scheme, host, port)
        return status, cr, body, cur
    logger.warning(f"[极速] 重定向超过 {max_hops} 跳，放弃 {short_url_for_log(cur)}")
    return 0, None, b"", cur


def probe_range_support(url: str, headers: dict, cfg: dict,
                        logger: logging.Logger, pool: _ConnPool):
    """
    一次探测拿三样：完整总长 total、是否支持 Range、前 4KB 的 md5（P2 用）。
    Range: bytes=0-<sample-1>；206 + Content-Range 即证明可切块。
    """
    sc = speed_cfg(cfg)
    sample = max(1024, int(sc.get("cdn_sample_bytes", 4096)))
    cached = cached_final_url(url, int(sc.get("final_url_cache_sec", 300)))
    probe_url = cached or url
    try:
        status, cr, body, final = _range_request(
            pool, probe_url, headers, 0, sample - 1, logger)
    except Exception as e:
        logger.debug(f"[极速] Range 探测失败，回退串行: {e}")
        return None, False, "", probe_url
    if final and final != url:
        remember_final_url(url, final, int(sc.get("final_url_cache_sec", 300)))
        logger.info(f"[极速] 缓存 CDN 直连地址（后续分片不再重走 302）: "
                    f"{short_url_for_log(final)}")
    if status == 206 and cr and cr[2] > 0:
        total = cr[2]
        digest = hashlib.md5(body[:sample]).hexdigest()
        return total, True, digest, final
    # 200：忽略 Range，不支持切块；仍可拿 Content-Length 作 hint
    if status == 200:
        digest = hashlib.md5(body[:sample]).hexdigest()
        return None, False, digest, final
    logger.debug(f"[极速] 探测返回 HTTP {status}，回退串行")
    return None, False, "", final


def verify_mirrors(url: str, mirrors: List[str], headers: dict, cfg: dict,
                   logger: logging.Logger, pool: _ConnPool,
                   main_md5: str) -> List[str]:
    """
    P2：抽样比对各候选 CDN 前 4KB 的 md5，只有确认是同一文件的镜像才参与分流。
    不一致（或取不到）的域名直接剔除，避免把广告/推荐视频的字节拼进来。
    """
    sc = speed_cfg(cfg)
    if not sc.get("multi_cdn", True) or not mirrors or not main_md5:
        return [url]
    sample = max(1024, int(sc.get("cdn_sample_bytes", 4096)))
    good = [url]
    seen = {url}
    for m in mirrors:
        if not m or m in seen:
            continue
        seen.add(m)
        host = _split_url(m)[1]
        try:
            st, cr, body, _ = _range_request(pool, m, headers, 0, sample - 1, logger)
            if st in (200, 206) and hashlib.md5(body[:sample]).hexdigest() == main_md5:
                good.append(m)
                logger.info(f"[极速][P2] CDN 镜像校验通过，加入分流: {host}")
            else:
                logger.warning(f"[极速][P2] CDN 镜像抽样不一致，剔除: {host}")
        except Exception as e:
            logger.warning(f"[极速][P2] CDN 镜像不可用({e})，剔除: {host}")
    return good


def fetch_parallel(url: str, headers: dict, cfg: dict,
                   logger: logging.Logger, fd: int,
                   expected_hint: Optional[int] = None,
                   start_offset: int = 0,
                   mirrors: Optional[List[str]] = None):
    """
    P1/P3：单文件多 Range 并发 + os.pwrite 按偏移写入预分配 .part。
    返回 (ok, written, expected, head32, covered)；ok=False 时调用方回退串行。

    完整性红线不变：全块写完 -> 覆盖区间无空洞 -> 逐 MP4 box + ffprobe 校验
    -> 才允许 rename / 写 stdout。任一块彻底失败即整体失败。
    """
    sc = speed_cfg(cfg)
    dc = download_cfg(cfg)
    timeout = int(sc.get("range_timeout_sec", dc.get("timeout_sec", 60)))
    pool = _ConnPool(timeout, bool(sc.get("keep_alive", True)))
    try:
        total, supports, main_md5, final = probe_range_support(
            url, headers, cfg, logger, pool)
        if not total or not supports:
            logger.info("[极速] CDN 不支持 Range 切块（或探测失败），回退串行单连接")
            return False, 0, total, b"", []
        if expected_hint and expected_hint > total:
            logger.warning(f"[极速] 探测总长 {total} 小于嗅探 hint {expected_hint}，"
                           "以探测值为准（hint 可能是单片长度）")
        if total <= start_offset:
            logger.warning("[极速] 探测总长不大于已有字节数，回退串行复核")
            return False, 0, total, b"", []

        real_url = cached_final_url(url, int(sc.get("final_url_cache_sec", 300))) or final or url
        targets = verify_mirrors(real_url, mirrors or [], headers, cfg,
                                 logger, pool, main_md5) if mirrors else [real_url]

        min_bytes = int(float(sc.get("min_parallel_size_mb", 0.05)) * 1024 * 1024)
        need = total - start_offset
        if need < min_bytes:
            logger.info(f"[极速] 剩余 {need} 字节过小，不切块，回退串行单连接")
            return False, 0, total, b"", []

        base_n = max(1, min(int(sc.get("parallel_ranges", 6)),
                            int(sc.get("max_parallel_ranges", 12)),
                            max(1, need // max(1, int(float(sc.get("min_part_mb", 1))
                                                      * 1024 * 1024)))))
        n = adapt_parallel(base_n, int(sc.get("max_parallel_ranges", 12)),
                           bool(sc.get("linear_adapt", True)))
        if n != base_n:
            logger.info(f"[极速][自适应] 依上次单位连接速率线性调整 "
                        f"{base_n} -> {n} 块（硬上限 "
                        f"{int(sc.get('max_parallel_ranges', 12))}，非指数退避）")
        t_start = time.time()
        step = (need + n - 1) // n
        blocks = []
        for i in range(n):
            a = start_offset + i * step
            b = min(total - 1, a + step - 1)
            if a > b:
                break
            blocks.append((a, b, targets[i % len(targets)]))
        logger.info(f"[极速][P1] {total} 字节 / {len(blocks)} 块并发 "
                    f"({len(targets)} 个 CDN 出口) / 起点 {start_offset} / "
                    f"每块约 {step / 1024 / 1024:.2f}MB")

        os.ftruncate(fd, total)
        covered = []
        cov_lock = threading.Lock()
        failed = []
        fixed_delay = float(dc.get("fixed_retry_delay_sec", 1.0))
        retries = max(1, int((cfg or {}).get("retry", 3)))

        def one(block):
            a, b, target = block
            for attempt in range(1, retries + 1):
                try:
                    st, cr, body, _ = _range_request(
                        pool, target, headers, a, b, logger)
                    want = b - a + 1
                    if st == 206 and len(body) == want and (not cr or cr[0] == a):
                        os.pwrite(fd, body, a)
                        with cov_lock:
                            covered.append((a, b))
                        return a, want
                    # 服务器只给了一片或忽略 Range：该块失败
                    if st == 200 and len(body) >= want and a == 0:
                        os.pwrite(fd, body[:want], a)
                        with cov_lock:
                            covered.append((a, b))
                        return a, want
                except Exception as e:
                    logger.debug(f"[极速] 块 {a}-{b} 异常: {e}")
                if attempt < retries:
                    time.sleep(fixed_delay)   # 固定短延迟，不做指数退避
            with cov_lock:
                failed.append((a, b))
            return a, 0

        with concurrent.futures.ThreadPoolExecutor(max_workers=len(blocks)) as ex:
            list(ex.map(one, blocks))

        if failed:
            logger.error(f"[极速] {len(failed)} 个块最终失败，整体放弃并回退串行；"
                         "不会交付半截文件")
            return False, 0, total, b"", covered

        # P3：边写边累计的覆盖区间必须严格铺满 [start_offset, total)
        if sc.get("track_coverage", True):
            covered.sort()
            pos = start_offset
            for a, b in covered:
                if a != pos:
                    logger.error(f"[极速][P3] 覆盖区间有空洞：期望 {pos} 实际从 {a} 开始，"
                                 "拒绝交付")
                    return False, 0, total, b"", covered
                pos = b + 1
            if pos != total:
                logger.error(f"[极速][P3] 覆盖只到 {pos}/{total}，拒绝交付")
                return False, 0, total, b"", covered

        # os.pread 从绝对偏移 0 读且不改变文件位置；os.dup 会共享偏移，
        # 续传时偏移在 start_offset，会把中间字节当成文件头导致误判。
        try:
            head = os.pread(fd, 32, 0)
        except (AttributeError, OSError):
            try:
                with open(f"/proc/self/fd/{fd}", "rb") as hf:
                    head = hf.read(32)
            except Exception:
                head = b""
        elapsed = max(0.001, time.time() - t_start)
        with _SPEED_LOCK:
            _LAST_SPEED["bps"] = (total - start_offset) / elapsed
            _LAST_SPEED["n"] = n
        logger.info(f"[极速][P1] 全部 {len(blocks)} 块写入完成，"
                    f"覆盖 {total - start_offset}/{total - start_offset} 字节，"
                    f"{(total - start_offset) / elapsed / 1024 / 1024:.1f} MB/s")
        return True, total, total, head, covered
    except Exception as e:
        logger.warning(f"[极速] 并行下载异常，回退串行: {e}")
        return False, 0, expected_hint, b"", []
    finally:
        pool.close_all()


def fetch_video_stream(url: str, headers: dict, cfg: Optional[dict],
                       logger: logging.Logger, write_fn,
                       expected_hint: Optional[int] = None,
                       initial_written: int = 0,
                       initial_head: bytes = b"") -> Tuple[bool, int, Optional[int], bytes]:
    """
    把「完整」视频流交给 write_fn，返回 (是否完整, 实际写入, 期望总长, 文件头32字节)。

    抖音 CDN 对播放请求常返回 206 Partial Content：Content-Length 只是这一片，
    Content-Range: bytes 0-1048575/5242880 里的 total 才是完整长度。旧版读到
    EOF 就交付，于是产出 moov 在前、mdat 被砍断的 MP4（ffplay 一路 partial file）。

    这里：首次显式 Range: bytes=0- 索要完整资源；若仍拿到 206 分片，就按
    Range: bytes=<已写>- 逐片续传，直到写满 Content-Range 的 total；
    服务器不给总长时把长度标记为不可信，最终交给 MP4 box 结构校验兜底。
    """
    dc = download_cfg(cfg)
    sc = speed_cfg(cfg)
    # P0：串行路径也用大块 read；--no-speed 时回到保守的 download.chunk_size_kb
    kb = (sc.get("chunk_size_kb", dc.get("chunk_size_kb", 64))
          if sc.get("enabled", True) else dc.get("chunk_size_kb", 64))
    chunk_size = max(4096, int(kb) * 1024)
    # 新旧键名兼容：config.json 写新键，仍接受旧键覆盖
    timeout = int(dc.get("timeout_sec", dc.get("read_timeout_sec", 60)))
    max_parts = max(1, int(dc.get("max_resume_attempts",
                                 dc.get("max_resume_parts", 32))))
    range_resume = bool(dc.get("range_resume", True))
    cross_check = bool(dc.get("cross_check_sniff_size", True))
    # 请求头里绝不能残留业务侧传来的 Range：否则 CDN 每次都只回同一片
    base_headers = {k: v for k, v in (headers or {}).items()
                    if str(k).lower() != "range"}
    # 嗅探阶段拿到的全长作为交叉校验基线，不可被单片 Content-Length 拉低
    expected = expected_hint if (cross_check and expected_hint
                                 and expected_hint > 0) else None
    expected_uncertain = False
    # 断点续传：从已有字节数开始，首请求就带 Range: bytes=<written>-
    written = max(0, int(initial_written or 0))
    head = bytearray((initial_head or b"")[:32])
    parts = 0
    if written > 0:
        logger.info(f"[续传] 从已有 {written} 字节处继续，首请求 Range: bytes={written}-")
    first_handler, first_final = None, None

    while True:
        parts += 1
        req_headers = dict(base_headers)
        if written > 0 and range_resume:
            req_headers["Range"] = f"bytes={written}-"
        elif written == 0 and dc.get("force_full_range", True):
            # 明确索要完整资源，避免命中浏览器播放时缓存下来的 206 分片
            req_headers["Range"] = "bytes=0-"
        elif written > 0 and not range_resume:
            logger.error("[续传] 已有数据但 range_resume 已关闭，无法续传")
            return False, written, expected, bytes(head)
        opener, handler = build_download_opener(cfg, logger)
        req = urllib.request.Request(url, headers=req_headers)
        got = 0
        try:
            response = opener.open(req, timeout=timeout)
        except urllib.error.HTTPError as he:
            # 416 = 已越过文件末尾：正常收尾，交给 MP4 box 校验兜底
            if written > 0 and he.code in (416, 404):
                logger.info(f"[下载] Range 探测收到 HTTP {he.code}，"
                            f"确认服务器无更多数据（已写 {written} 字节）")
                expected = written
                expected_uncertain = False
                break
            raise
        with response as r:
            if first_handler is None:
                first_handler, first_final = handler, r.geturl()
            code = getattr(r, "status", None) or r.getcode()
            exp, cr = response_expected_size(r)
            if exp and exp > 0:
                if cr and cr[2] > 0:
                    # Content-Range 里的 total 才是可信的完整长度
                    expected = max(expected or 0, cr[2])
                    expected_uncertain = False
                elif code == 206 and expected is None:
                    # 206 却只给了本片 Content-Length：不能据此认定文件已完整
                    expected = exp
                    expected_uncertain = True
                    logger.warning("[下载] 206 响应未给出完整总长(无 Content-Range total)，"
                                   "单片长度不可信；追加探测并以 MP4 box 校验为最终判据")
                elif expected is None:
                    # 200 完整响应：Content-Length 就是完整长度，可信
                    expected = exp

            # 续传响应必须严格从 written 开始，否则 CDN 不支持 Range，继续只会重复写
            if written > 0:
                if not cr or cr[0] != written:
                    logger.error("[下载] CDN 未按 Range 返回后续分片"
                                 "（返回了完整 200 或起点不匹配），无法补齐")
                    return False, written, expected, bytes(head)
            elif cr and cr[0] != 0:
                logger.error(f"[下载] 首个响应不是从第 0 字节开始的分片 "
                             f"(Content-Range 起点={cr[0]})，拒绝拼接错位数据")
                return False, written, expected, bytes(head)

            if dc["log_range_progress"] and (code == 206 or written > 0):
                logger.info(f"[下载] 第 {parts} 片: HTTP {code}, "
                            f"起点={written}, 本片长度={exp or '未知'}, "
                            f"完整总长={expected or '未知'}")
            if code == 206 and dc.get("reject_partial_206", True) \
                    and not range_resume and expected \
                    and exp and exp < expected:
                logger.error("[下载] 收到未覆盖全长的 206 分片，且 range_resume 已关闭；"
                             "拒绝产出 partial MP4")
                return False, written, expected, bytes(head)

            while True:
                chunk = r.read(chunk_size)
                if not chunk:
                    break
                write_fn(chunk)
                if len(head) < 32:
                    head.extend(chunk[:32 - len(head)])
                written += len(chunk)
                got += len(chunk)

        log_redirect_chain(logger, url, first_handler, first_final)
        first_handler = None   # 只打一次跳转链

        if expected is None or (written >= expected and not expected_uncertain):
            break
        if expected_uncertain and written >= expected:
            # 再要一片：服务器若还有数据就继续续传，没有则说明确实到尾
            logger.info(f"[下载] 已写 {written} 字节但总长未知，"
                        "追加一次 Range 探测以确认未被截断")
        if not range_resume:
            logger.error(f"[下载] 只拿到 {written}/{expected} 字节，"
                         "range_resume 已关闭，拒绝产出 partial MP4")
            return False, written, expected, bytes(head)
        if got == 0:
            logger.error(f"[下载] 续传无数据（停在 {written}/{expected} 字节），"
                         "拒绝产出 partial MP4")
            return False, written, expected, bytes(head)
        if parts >= max_parts:
            logger.error(f"[下载] 续传超过 {max_parts} 片仍未写满 "
                         f"({written}/{expected})，拒绝产出 partial MP4")
            return False, written, expected, bytes(head)
        if dc["log_range_progress"]:
            logger.info(f"[下载] 已写 {written}/{expected} 字节 "
                        f"({100.0 * written / expected:.1f}%)，继续请求下一片")

    return True, written, expected, bytes(head)


def scan_mp4_boxes(path: str, logger: logging.Logger,
                   data: Optional[bytes] = None) -> Tuple[bool, str, List[str]]:
    """
    逐顶层 box 遍历 MP4：每个 box 声明的长度必须落在数据内。
    ffplay 的 `partial file` 本质就是 mdat/moof 声明的长度超出文件末尾，
    光比对总字节数不一定抓得到（CDN 可能给错 Content-Length），box 检查能兜死。
    传 data 时直接扫内存字节（stdout 的内存缓冲模式），否则从 path 读文件。
    """
    try:
        blob = data if data is not None else open(path, "rb").read()
        total = len(blob)
        boxes = []
        pos = 0
        while pos + 8 <= total:
            hdr = blob[pos:pos + 8]
            if len(hdr) < 8:
                break
            box_size = struct.unpack(">I", hdr[:4])[0]
            typ = hdr[4:8].decode("latin-1", errors="replace")
            boxes.append(typ)
            min_head = 8
            if box_size == 1:                       # 64 位 largesize
                ext = blob[pos + 8:pos + 16]
                if len(ext) < 8:
                    return False, f"{typ} 的 largesize 字段不完整", boxes
                box_size = struct.unpack(">Q", ext)[0]
                min_head = 16
            elif box_size == 0:                     # 延伸到文件末尾
                box_size = total - pos
            if box_size < min_head:
                return False, f"{typ} 声明了非法长度 {box_size}", boxes
            if pos + box_size > total:
                return False, (f"{typ} 声明 {box_size} 字节，但数据只剩 "
                               f"{total - pos} 字节 —— MP4 被截断，"
                               "ffplay 会报一堆 partial file"), boxes
            pos += box_size
        if pos != total:
            return False, (f"数据末尾残留 {total - pos} 字节，不足一个完整 box —— "
                           "MP4 被截断，ffplay 会报 partial file"), boxes
        if not boxes:
            return False, "未解析出任何 MP4 box（可能不是视频文件）", boxes
        return True, "", boxes
    except Exception as e:
        return False, f"box 扫描异常: {e}", []


def ffprobe_check(path: str, logger: logging.Logger) -> Tuple[bool, str]:
    """
    可选的容器级终检：用 ffprobe 数包，捕获 box 扫描看不出的内部截断。
    未安装 ffprobe 时自动跳过（返回 True 并说明），不引入硬依赖。
    ffplay 的 `partial file` 在 ffprobe 里会同样出现在 stderr，据此判定。
    """
    import shutil
    import subprocess
    exe = shutil.which("ffprobe")
    if not exe:
        logger.info("[完整性] 未找到 ffprobe，跳过容器级终检"
                    "（MP4 box 结构校验已通过）")
        return True, "未安装 ffprobe，已跳过"
    try:
        # P3：轻量模式不数全包（大文件能省一次全量解码扫描）；
        # 截断检测仍由逐 MP4 box 全量扫描负责，不会因此放宽。
        light = bool(_FFPROBE_LIGHT)
        show = ("format=duration" if light else "stream=nb_read_packets")
        args = [exe, "-v", "error"]
        if not light:
            args.append("-count_packets")
        args += ["-show_entries", show, "-of", "csv=p=0", path]
        r = subprocess.run(args, capture_output=True, timeout=120)
        err = safe_text(r.stderr).lower()
        bad = ("partial file" in err or "invalid data" in err
               or "moov atom not found" in err or "could not find codec" in err)
        if r.returncode != 0 or bad:
            return False, (f"ffprobe 报容器错误（rc={r.returncode}）: "
                           f"{safe_text(r.stderr)[:200]}")
        return True, "ffprobe 容器校验通过"
    except Exception as e:
        logger.info(f"[完整性] ffprobe 不可用，跳过容器级终检: {e}")
        return True, f"ffprobe 跳过: {e}"


def verify_download_integrity(written: int, expected: Optional[int],
                              head: bytes, cfg: Optional[dict],
                              logger: logging.Logger,
                              path: Optional[str] = None,
                              data: Optional[bytes] = None) -> bool:
    """写完后校验：字节数 + ftyp 头 + 顶层 box 完整性 + 最小体积。"""
    dc = download_cfg(cfg)
    if not dc.get("verify_integrity", True):
        return True
    if expected and written < expected:
        logger.error(f"[完整性] 下载被截断：只拿到 {written}/{expected} 字节 "
                     f"({100.0 * written / expected:.1f}%)。"
                     "这是 CDN 只返回了 206 首片或连接提前断开，"
                     "拒绝产出 ffplay 会报一堆 partial file 的坏 MP4")
        return False
    if dc.get("require_ftyp", True) and b"ftyp" not in head[:16]:
        logger.error("[完整性] 文件头不是 MP4（前 16 字节无 ftyp），"
                     "可能是错误页/HTML/播放列表文本，拒绝交付")
        return False
    vs = (cfg or {}).get("video_select", {}) if isinstance(cfg, dict) else {}
    min_real_mb = float(vs.get("min_real_video_mb", 0.8))
    if written < int(min_real_mb * 1024 * 1024):
        logger.error(f"[完整性] 实际仅 {written / 1024 / 1024:.2f}MB "
                     f"(< {min_real_mb}MB)，拒绝交付异常小文件")
        return False
    if dc.get("check_mp4_boxes", True) and (path or data is not None):
        ok, reason, boxes = scan_mp4_boxes(path or "", logger, data=data)
        if not ok:
            logger.error(f"[完整性] {reason}，拒绝交付")
            return False
        if dc.get("require_moov_or_moof", True) and \
                not any(b in ("moov", "moof") for b in boxes):
            logger.error("[完整性] 缺少 moov/moof（索引在文件外或文件被砍断），"
                         "拒绝交付；MP4 顶层 box: " + ",".join(boxes[:10]))
            return False
        logger.info(f"[完整性] MP4 顶层 box 完整: {','.join(boxes[:8])}")
    if dc.get("ffprobe_verify", True) and path:
        ok, reason = ffprobe_check(path, logger)
        if not ok:
            logger.error(f"[完整性] ffprobe 容器校验失败：{reason}，拒绝交付")
            return False
    logger.info(f"[完整性] 校验通过: {written} 字节"
                + (f" / 期望 {expected}" if expected else "（CDN 未给总长，已用 box 结构校验）"))
    return True


def faststart_in_place(path: str, logger: logging.Logger) -> None:
    """可选：把 moov 挪到文件头，便于边下边播。没有 ffmpeg 或失败都静默跳过。"""
    import shutil
    import subprocess
    exe = shutil.which("ffmpeg")
    if not exe:
        logger.info("[faststart] 未找到 ffmpeg，跳过（不影响交付）")
        return
    tmp = path + ".fs.mp4"
    try:
        r = subprocess.run(
            [exe, "-loglevel", "error", "-y", "-i", path,
             "-c", "copy", "-movflags", "+faststart", tmp],
            capture_output=True, timeout=120)
        if r.returncode == 0 and os.path.getsize(tmp) > 0:
            os.replace(tmp, path)
            logger.info("[faststart] 已把 moov 移到文件头")
        else:
            logger.warning("[faststart] ffmpeg 处理失败，保留原文件")
    except Exception as e:
        logger.warning(f"[faststart] 跳过: {e}")
    finally:
        try:
            if os.path.exists(tmp):
                os.remove(tmp)
        except OSError:
            pass


def download_file(url: str, dest: str, headers: dict, logger: logging.Logger,
                  cfg: Optional[dict] = None,
                  expected_hint: Optional[int] = None) -> bool:
    """
    落盘闭环：已完整直接跳过 / 不完整断点续传 / 全新下载 -> 校验 -> 原子 rename。
    任何校验不过都删 .part 并拒绝交付，绝不覆盖成半截文件。
    """
    dc = download_cfg(cfg)
    part = dest + ".part"

    # ---- 1. 已存在文件快速体检（纯本地，不发网络请求）----
    status, have, reason = ("missing", 0, "")
    if dc.get("skip_complete_files", True):
        status, have, reason = quick_check_existing(dest, cfg, logger)
    if status == "complete":
        logger.info(f"[跳过] 已完整: {dest} ({have / 1024 / 1024:.2f} MB)，"
                    "无需重新下载")
        return True

    # ---- 2. 选择续传起点：优先复用 .part，其次复用不完整的目标文件 ----
    initial = 0
    initial_head = b""
    if dc.get("resume_partial_files", True):
        if dc.get("reuse_part_file", True) and os.path.exists(part):
            psz = os.path.getsize(part)
            if psz > 0:
                initial = psz
                logger.info(f"[续传] 复用残留 .part: {part} ({initial} 字节)")
        if initial == 0 and status == "partial" and have > 0:
            try:
                import shutil as _sh
                _sh.copyfile(dest, part)
                initial = have
                logger.info(f"[续传] 已有文件不完整({reason})，"
                            f"从 {initial} 字节处续传补齐")
            except OSError as e:
                logger.warning(f"[续传] 无法复用已有文件({e})，改为全新下载")
                initial = 0
    if initial == 0 and os.path.exists(part):
        try:
            os.remove(part)
        except OSError:
            pass
    if initial > 0:
        try:
            with open(part, "rb") as f:
                initial_head = f.read(32)
        except OSError:
            initial_head = b""

    # ---- 3. 下载 / 续传（P1 优先多 Range 并发，失败回退串行）----
    try:
        sc = speed_cfg(cfg)
        sync_ffprobe_light(cfg)
        # w+b / r+b：并行路径用 os.pwrite 按偏移写、os.pread 读文件头，必须可读写
        mode = "r+b" if initial > 0 else "w+b"
        with open(part, mode) as f:
            if initial > 0:
                f.seek(initial)
            ok, written, expected, head = False, initial, expected_hint, initial_head
            if sc.get("enabled", True):
                pok, pw, pe, ph, cov = fetch_parallel(
                    url, headers, cfg, logger, f.fileno(),
                    expected_hint=expected_hint, start_offset=initial,
                    mirrors=(cfg or {}).get("_mirrors") if isinstance(cfg, dict) else None)
                if pok:
                    ok, written, expected, head = True, pw, pe, ph
                else:
                    # 并行失败可能已写入部分块：截回续传起点再串行补齐
                    f.flush()
                    os.ftruncate(f.fileno(), initial)
                    f.seek(initial)
            if not ok:
                ok, written, expected, head = fetch_video_stream(
                    url, headers, cfg, logger, f.write, expected_hint,
                    initial_written=initial, initial_head=initial_head)
        if not ok or not verify_download_integrity(
                written, expected, head, cfg, logger, path=part):
            try:
                if os.path.exists(part):
                    os.remove(part)
            except OSError:
                pass
            return False
        if dc.get("ffmpeg_faststart", False):
            faststart_in_place(part, logger)
        os.replace(part, dest)
        logger.info(f"已下载: {dest} ({written / 1024 / 1024:.2f} MB)"
                    + (" [断点续传补齐]" if initial > 0 else ""))

        # ---- 4. --minutes：更新头部 + 补结束（不能低于视频时长已在上游钳制）----
        if cfg and cfg.get("clip_minutes") is not None and \
                dc.get("remux_after_clip", True):
            remux_update_header(dest, logger,
                                target_seconds=cfg.get("_target_seconds"),
                                allow_clip=bool(cfg.get("allow_clip")))
        return True
    except Exception as e:
        logger.error(f"下载失败 {url}: {e}")
        try:
            if os.path.exists(part):
                os.remove(part)
        except OSError:
            pass
        return False


def quick_check_existing(dest: str, cfg: Optional[dict],
                         logger: logging.Logger) -> Tuple[str, int, str]:
    """
    落盘前快速体检已存在文件，返回 (status, size, reason)：
      complete -> 直接跳过，不重复下载（回避重复/指数式重下）
      partial  -> 从末尾断点续传补齐
      missing  -> 正常下载
    只做本地读取 + 可选 ffprobe，不发起任何网络请求，所以很快。
    """
    dc = download_cfg(cfg)
    if not os.path.exists(dest):
        return "missing", 0, "文件不存在"
    try:
        size = os.path.getsize(dest)
    except OSError as e:
        return "missing", 0, f"无法读取: {e}"
    if size == 0:
        return "partial", 0, "空文件"
    try:
        with open(dest, "rb") as f:
            head = f.read(32)
    except OSError as e:
        return "partial", size, f"无法读文件头: {e}"
    if dc.get("require_ftyp", True) and b"ftyp" not in head[:16]:
        return "partial", size, "无 ftyp 头（HTML/错误页/播放列表）"
    if dc.get("check_mp4_boxes", True):
        ok, why, boxes = scan_mp4_boxes(dest, logger)
        if not ok:
            return "partial", size, why
        if dc.get("require_moov_or_moof", True) and \
                not any(b in ("moov", "moof") for b in boxes):
            return "partial", size, "缺少 moov/moof 索引"
    if dc.get("ffprobe_verify", True):
        ok, why = ffprobe_check(dest, logger)
        if not ok:
            return "partial", size, why
    return "complete", size, "结构完整，直接跳过"


def remux_update_header(path: str, logger: logging.Logger,
                        target_seconds: Optional[float] = None,
                        allow_clip: bool = False) -> bool:
    """
    「自动更新头部并补结束」：用 ffmpeg 无损重封装，把 moov 提到文件头、
    重新闭合 mdat，必要时按 -t 截取。失败保留原文件（不破坏已校验通过的完整文件）。
    """
    import shutil as _sh
    import subprocess as _sp
    exe = _sh.which("ffmpeg")
    if not exe:
        logger.warning("[重封装] 未找到 ffmpeg，跳过（文件本身已通过完整性校验）")
        return True
    tmp = path + ".remux.mp4"
    cmd = [exe, "-loglevel", "error", "-y", "-i", path, "-c", "copy",
           "-movflags", "+faststart"]
    if allow_clip and target_seconds and target_seconds > 0:
        cmd += ["-t", f"{target_seconds:.3f}"]
    cmd.append(tmp)
    try:
        r = _sp.run(cmd, capture_output=True, timeout=300)
        if r.returncode == 0 and os.path.getsize(tmp) > 0:
            ok, why, _ = scan_mp4_boxes(tmp, logger)
            if not ok:
                logger.warning(f"[重封装] 产物结构异常({why})，保留原文件")
                return True
            os.replace(tmp, path)
            logger.info("[重封装] 已更新 MP4 头部(moov)并补齐结束 box")
            return True
        logger.warning(f"[重封装] ffmpeg 失败，保留原文件: "
                       f"{safe_text(r.stderr)[:160]}")
        return True
    except Exception as e:
        logger.warning(f"[重封装] 跳过: {e}")
        return True
    finally:
        try:
            if os.path.exists(tmp):
                os.remove(tmp)
        except OSError:
            pass


def short_url_hash(short_url: str) -> str:
    """aweme_id 提取失败时的兜底标识：输入链接的 SHA1 前 10 位（长短链通用）。"""
    return hashlib.sha1(safe_text(short_url).encode("utf-8", errors="replace")).hexdigest()[:10]


def stream_to_stdout(url: str, headers: dict, logger: logging.Logger,
                     cfg: Optional[dict] = None,
                     expected_hint: Optional[int] = None) -> bool:
    """
    把「完整且合法」的视频写到 sys.stdout.buffer。日志一律走 stderr / 日志文件。

    绝不边下边写：字节一旦进入 stdout 就无法回收，下游 ffmpeg 只能拿到半截文件。
    两种缓冲方式都必须先完成完整性校验，通过后才一次性写出：
      verify_before_stdout=true （默认）-> 临时文件缓冲，省内存，适合大视频
      verify_before_stdout=false        -> 内存 BytesIO 缓冲，不落盘，适合小视频
    校验不过：stdout 写出 0 字节、删掉临时文件、明确报错并返回 False。
    """
    dc = download_cfg(cfg)
    out = sys.stdout.buffer
    tmp_path = None
    try:
        sc = speed_cfg(cfg)
        sync_ffprobe_light(cfg)
        if dc.get("verify_before_stdout", True):
            fd, tmp_path = tempfile.mkstemp(prefix="douyin_stream_", suffix=".mp4")
            with os.fdopen(fd, "w+b") as f:
                ok, written, expected, head = False, 0, expected_hint, b""
                if sc.get("enabled", True):
                    pok, pw, pe, ph, cov = fetch_parallel(
                        url, headers, cfg, logger, f.fileno(),
                        expected_hint=expected_hint,
                        mirrors=(cfg or {}).get("_mirrors") if isinstance(cfg, dict) else None)
                    if pok:
                        ok, written, expected, head = True, pw, pe, ph
                    else:
                        f.flush(); os.ftruncate(f.fileno(), 0); f.seek(0)
                if not ok:
                    ok, written, expected, head = fetch_video_stream(
                        url, headers, cfg, logger, f.write, expected_hint)
            payload_path, payload_data = tmp_path, None
        else:
            logger.info("[标准输出] verify_before_stdout=false：改用内存缓冲，"
                        "仍会在校验通过后才写出（不落盘，大视频请注意内存占用）")
            buf = io.BytesIO()
            ok, written, expected, head = fetch_video_stream(
                url, headers, cfg, logger, buf.write, expected_hint)
            payload_path, payload_data = None, buf.getvalue()

        if not ok or not verify_download_integrity(
                written, expected, head, cfg, logger,
                path=payload_path, data=payload_data):
            logger.error("[标准输出] 校验未通过：本次 stdout 写出 0 字节"
                         "（非法/被截断的文件一个字节都不会输出）；"
                         "请检查 CDN 是否只返回 206 分片，或改用 -d DIR 落盘排查")
            return False

        # 走到这里才允许接触 stdout
        if payload_data is not None:
            out.write(payload_data)
            out.flush()
        else:
            # P3：Linux 上用 sendfile 从临时文件直拷，省一次用户态拷贝；
            # BytesIO / 非 POSIX 输出自动回退到普通 read+write
            sent = False
            if sc.get("enabled", True) and sc.get("sendfile_stdout", True) \
                    and hasattr(out, "fileno"):
                try:
                    with open(payload_path, "rb") as src:
                        n = os.sendfile(out.fileno(), src.fileno(), 0, written)
                    sent = (n == written)
                    if sent:
                        logger.debug(f"[极速][P3] sendfile 直拷 {n} 字节")
                except (OSError, AttributeError, io.UnsupportedOperation,
                        ValueError, TypeError):
                    sent = False
            if not sent:
                with open(payload_path, "rb") as f:
                    while True:
                        chunk = f.read(1024 * 256)
                        if not chunk:
                            break
                        out.write(chunk)
                        out.flush()
        logger.info(f"已向标准输出写出 {written / 1024 / 1024:.2f} MB（完整性校验通过）")
        return True
    except Exception as e:
        logger.error(f"标准输出写入失败 {url}: {e}；本次不保证 stdout 完整性")
        return False
    finally:
        if tmp_path:
            try:
                if os.path.exists(tmp_path):
                    os.remove(tmp_path)
            except OSError:
                pass

# ----------------------------- 主流程 -----------------------------

def _resolve_to_job(short_url: str, cfg: dict, browser,
                    logger: logging.Logger) -> Optional[dict]:
    """
    解析阶段（P0 流水线左半）：只用 playwright 打开页面、关浮层、触发播放、
    嗅探真实流、读 DOM 时长、算标题与目标路径。返回一个纯字符串/数字的 job，
    不持有任何 page/context 对象，因此可以安全地跨线程交给下载线程池。

    图文作品（/note/ 或 DOM 无就绪 <video> 但有一组 CDN 大图）走 photo 分支，
    避免傻等 8 轮视频元素；视频嗅探失败时也会用全程收集到的图片兜底。
    """
    context = None
    try:
        spoof = spoof_cfg(cfg)
        v = spoof["client_version"]
        inj = spoof["electron_inject"]
        ua = effective_ua(cfg)
        logger.info(
            f"[伪装] douyin/{v['douyin']} awemePcClient Windows PC 客户端 | "
            f"Electron/{v['electron']} Chrome/{v['chrome']} Node/{v['node']} | "
            f"操作系统: {spoof['os_name']} "
            f"(navigator.platform={spoof['platform']}, "
            f"UA-CH={spoof['ua_platform']} {spoof['ua_platform_version']})"
        )
        if inj.get("enabled"):
            logger.info("[伪装] 注入 Electron 运行时变量: window.process / require / "
                        "ipcRenderer / electron / DouyinBridge / TTElectron / "
                        "__douyin_pc_client__")
        ctx_kwargs = spoofed_context_kwargs(cfg)
        context = browser.new_context(**ctx_kwargs)
        inject_cookies(context, cfg, logger)
        if spoof["force_navigator"]:
            context.add_init_script(build_client_init_script(cfg))
        page = context.new_page()
        page.set_default_timeout(cfg["timeout_ms"])

        # 图文收集器：整个页面生命周期持续挂监听，跨刷新累积去重。
        # 与视频嗅探的监听器互不干扰，视频嗅探失败时用它兜底判定图文。
        pc = photo_cfg(cfg)
        photos_on = bool(pc.get("enabled", True))
        photo_collector: "OrderedDict[str, dict]" = OrderedDict()
        photo_dom: List[str] = []
        if photos_on:
            page.on("response",
                    lambda r: collect_photo_response(r, photo_collector, cfg, logger))

        logger.info(f"正在打开: {short_url}")
        real_url = follow_browser_redirects(page, short_url, cfg, logger)
        if not real_url:
            return None

        mirrors: List[str] = []
        photo_urls: List[str] = []
        is_photo = False
        if photos_on:
            forced_photo = bool(pc.get("forced", False)) or bool(cfg.get("photo_only"))
            verdict = True if forced_photo else detect_photo_post(page, real_url, cfg, logger)
            if verdict is True:
                logger.info("[图文] 判定为图文作品（/note/ 或图集 DOM，无就绪视频），"
                            "跳过视频嗅探，直接翻页收集图片")
                photo_urls = sniff_photo_urls(
                    page, photo_collector, cfg, logger,
                    cfg.get("interaction", {}), dom_order=photo_dom)
                is_photo = bool(photo_urls)

        video = None
        if not is_photo:
            video = sniff_video_source(page, cfg["video_select"], logger,
                                       cfg.get("redirect"),
                                       cfg.get("interaction", {}),
                                       collector=mirrors)
            if not video:
                # 兜底：视频 8 轮全空但网络层确实收到过作品大图 -> 按图文处理
                if photos_on:
                    # 视频 8 轮全空，也补一次 DOM 快照再合并，避免漏判图文
                    if pc.get("dom_collect", True):
                        collect_photo_dom_urls(page, photo_dom, cfg, logger)
                    photo_urls = merge_photo_sources(
                        photo_dom, photo_collector, cfg, logger)
                    is_photo = bool(photo_urls)
                    if is_photo:
                        logger.warning(f"[图文] 视频嗅探未命中，但收集到 {len(photo_urls)} 张"
                                       "作品大图，改按图文作品处理")
                if not is_photo:
                    logger.error("未找到真实视频源/图文图片（已达最大刷新次数）：登录浮层未关掉 / "
                                 "视频没被点击触发播放（抖音不点就永远不请求 douyinvod.com 真实流），"
                                 "或本页只出现 effectcdn/UI 占位素材、<0.8MB 异常 mp4、m3u8。"
                                 "可尝试 --no-headless 人工登录过验证码、"
                                 "检查 interaction.dismiss_login_overlay / click_to_play，"
                                 "或调大 max_page_refresh / video_element_timeout_sec")
                    return None

        # ---- 公共：作品标题 / aweme_id / 安全文件名 ----
        def compute_names():
            t = get_title(page, logger)
            aid = extract_aweme_id(real_url, page, logger)
            if not aid:
                aid = short_url_hash(short_url)
                logger.debug(f"aweme_id 缺失，使用短链哈希兜底: {aid}")
            if not t:
                logger.info("未取到作品标题（站点兜底标题已被过滤），"
                            "使用默认名 + aweme_id 命名")
            elif contains_unparsable(t):
                logger.info(f"标题含不可解析字符，按前 2 字 + id 降级命名: {t!r}")
            fn = cfg.get("filename", {})
            b = safe_filename(
                t,
                aweme_id=aid,
                max_len=int(fn.get("max_len", 80)),
                prefix_chars=int(fn.get("unparsable_prefix_chars", 2)),
                separator=str(fn.get("separator", "_")),
                append_id_to_normal=bool(fn.get("append_id_to_normal_title", True)),
            )
            logger.info(f"命名: {b}")
            return t, aid, b

        headers = build_request_headers(cfg)
        ch = cookie_header(cfg)
        if ch:
            headers["Cookie"] = ch
        job_cfg = dict(cfg)                  # 线程内局部拷贝，不污染其它任务
        job_cfg["_mirrors"] = []

        # ---- 图文 job ----
        if is_photo:
            if cfg.get("clip_minutes") is not None:
                logger.warning("[图文] --minutes 只对视频有效，图文作品忽略该参数")
            title, aweme_id, base = compute_names()
            logger.info(f"[图文] 解析完成：{len(photo_urls)} 张图片，"
                        f"合并模式={pc.get('merge', 'none')}")
            return {
                "kind": "photos",
                "short_url": short_url,
                "photo_urls": photo_urls,
                "headers": headers,
                "base": base,
                "title": title,
                "aweme_id": aweme_id,
                "duration_sec": None,
                "target_seconds": None,
                "cfg": job_cfg,
            }

        # ---- 视频 job（原逻辑）----
        video_url, video_size, video_ctype = video

        duration_sec = extract_duration_from_page(page, logger)
        target_seconds = resolve_target_seconds(cfg, duration_sec, logger)
        if target_seconds is not None or duration_sec is not None:
            job_cfg["_duration_sec"] = duration_sec
            job_cfg["_target_seconds"] = target_seconds
            if cfg.get("stdout_mode"):
                logger.warning("--minutes 的重封装只在落盘模式生效；"
                               "stdout 流模式始终输出完整文件（不低于视频时长）")

        logger.info(f"选定视频源: {short_url_for_log(video_url)}  "
                    f"({video_size / 1024 / 1024:.2f}MB / {video_ctype})")

        if "mpegurl" in safe_text(video_ctype).lower():
            logger.error("抓到的是 m3u8/HLS 播放列表（纯文本），拒绝产出假 mp4；"
                         "请自行用 ffmpeg 处理该地址，或调大 max_page_refresh 等待 mp4 流")
            return None
        if not validate_video_source(video_url, video_size,
                                     cfg.get("video_select", {}), logger):
            return None

        job_cfg["_mirrors"] = [m for m in mirrors if m != video_url]
        expected_hint = video_size if video_size and video_size > 0 else None

        dest = ""
        title, aweme_id = "", ""
        if not cfg.get("stdout_mode"):
            title, aweme_id, base = compute_names()
            output_file = cfg.get("output_file")
            if output_file:
                p = Path(output_file)
                if str(p.parent) not in ("", "."):
                    p.parent.mkdir(parents=True, exist_ok=True)
                dest = str(p)
            else:
                out_dir = Path(cfg["download_dir"])
                out_dir.mkdir(parents=True, exist_ok=True)
                dest = str(out_dir / f"{base}.mp4")

        return {
            "kind": "video",
            "short_url": short_url,
            "video_url": video_url,
            "video_size": video_size,
            "video_ctype": video_ctype,
            "headers": headers,
            "expected_hint": expected_hint,
            "mirrors": job_cfg["_mirrors"],
            "title": title,
            "aweme_id": aweme_id,
            "dest": dest,
            "duration_sec": duration_sec,
            "target_seconds": target_seconds,
            "cfg": job_cfg,
        }
    except Exception as e:
        logger.error(f"解析失败 {short_url}: {e}")
        return None
    finally:
        if context:
            try:
                context.close()
            except Exception:
                pass


def _deliver_job(job: dict, logger: logging.Logger) -> bool:
    """下载阶段（P0 流水线右半）：纯 HTTP，不需要浏览器，可多线程并行。"""
    if job.get("kind") == "photos":
        return deliver_photos(job, logger)
    cfg = job["cfg"]
    if cfg.get("stdout_mode"):
        return stream_to_stdout(job["video_url"], job["headers"], logger, cfg,
                                expected_hint=job["expected_hint"])
    return download_file(job["video_url"], job["dest"], job["headers"], logger, cfg,
                         expected_hint=job["expected_hint"])


def process(short_url: str, cfg: dict, browser, logger: logging.Logger) -> bool:
    """兼容路径：解析 + 下载在同一线程完成（stdout 模式 / 关闭流水线时用）。"""
    job = _resolve_to_job(short_url, cfg, browser, logger)
    return bool(job) and _deliver_job(job, logger)


def resolve_job(short_url: str, cfg: dict, browser, logger: logging.Logger) -> Optional[dict]:
    """流水线用的解析入口：只返回 job，不下载。"""
    return _resolve_to_job(short_url, cfg, browser, logger)


def _launch_browser(pw, cfg: dict, logger: logging.Logger):
    """每个工作线程独立启动浏览器；sync playwright 对象不可跨线程共享。"""
    launch_args = {"headless": cfg["headless"]}
    inter = cfg.get("interaction", {}) or {}
    chrome_args = []
    if inter.get("autoplay_policy_arg", True):
        chrome_args.append("--autoplay-policy=no-user-gesture-required")
    if inter.get("mute_audio", True):
        chrome_args.append("--mute-audio")
    if chrome_args:
        launch_args["args"] = chrome_args
    if cfg.get("proxy"):
        launch_args["proxy"] = {"server": cfg["proxy"]}
    return pw.chromium.launch(**launch_args)


def _worker_resolve_and_download(u: str, cfg: dict, logger: logging.Logger) -> bool:
    """单个链接的完整流程：线程内独立 playwright -> 嗅探 -> 下载/跳过/续传。"""
    with sync_playwright() as pw:
        browser = _launch_browser(pw, cfg, logger)
        try:
            return process(u, cfg, browser, logger)
        finally:
            try:
                browser.close()
            except Exception:
                pass


def _pipeline_run(cfg: dict, tasks, logger: logging.Logger,
                  workers: int, retries: int, fixed_delay: float,
                  total: int) -> int:
    """
    P0 两级流水线：解析线程池（浏览器重活）持续产出 job，下载线程池（纯 HTTP）
    并行消费。浏览器渲染与 CDN 下载重叠，多链接时吞吐明显提升。
    sync playwright 实例不跨线程共享，每个解析任务自己开一个。
    """
    sc = speed_cfg(cfg)
    rworkers = max(1, min(int(sc.get("resolver_workers", 2)), len(tasks)))
    q = queue.Queue(maxsize=max(2, workers * 2))
    SENTINEL = object()
    ok_count = 0
    lock = threading.Lock()

    def resolver(task):
        i, u, per_cfg, dest_note = task
        logger.info(f"[{i}/{total}] 解析: {u}{dest_note}")
        job = None
        for attempt in range(1, retries + 1):
            try:
                with sync_playwright() as pw:
                    browser = _launch_browser(pw, per_cfg, logger)
                    try:
                        job = resolve_job(u, per_cfg, browser, logger)
                    finally:
                        try: browser.close()
                        except Exception: pass
                if job:
                    break
            except Exception as e:
                logger.error(f"[{i}/{total}] 解析线程异常: {e}")
            if attempt < retries:
                time.sleep(fixed_delay)
        if job:
            q.put((i, u, per_cfg, job))
        else:
            logger.error(f"最终失败: {u}（未解析出视频源，未产出文件）")

    def downloader():
        nonlocal ok_count
        while True:
            item = q.get()
            try:
                if item is SENTINEL:
                    return
                i, u, per_cfg, job = item
                success = False
                for attempt in range(1, retries + 1):
                    try:
                        if _deliver_job(job, logger):
                            success = True
                            break
                    except Exception as e:
                        logger.error(f"[{i}/{total}] 下载线程异常: {e}")
                    if attempt < retries:
                        logger.warning(f"[{i}/{total}] 第 {attempt}/{retries} 次失败，"
                                       f"固定 {fixed_delay}s 后重试 {u} ...")
                        time.sleep(fixed_delay)
                with lock:
                    if success:
                        ok_count += 1
                if not success:
                    logger.error(f"最终失败: {u}（未产出文件，.part 已清理）")
            finally:
                q.task_done()

    logger.info(f"[极速][P0] 两级流水线：解析 {rworkers} 线程 / 下载 {workers} 线程")
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as dex:
        dfuts = [dex.submit(downloader) for _ in range(workers)]
        with concurrent.futures.ThreadPoolExecutor(max_workers=rworkers) as rex:
            list(concurrent.futures.as_completed(
                [rex.submit(resolver, t) for t in tasks]))
        for _ in dfuts:
            q.put(SENTINEL)
        for f in dfuts:
            try: f.result()
            except Exception as e:
                logger.error(f"流水线下载线程异常: {e}")
    return ok_count


def dry_run_report(cfg: dict, urls: List[str], logger: logging.Logger) -> None:
    """只报告计划：不启动浏览器、不发起下载、不写 stdout 一个字节。"""
    dc = download_cfg(cfg)
    stdout_mode = bool(cfg.get("stdout_mode"))
    workers = 1 if stdout_mode else max(1, int(dc.get("max_workers", 4)))
    logger.info("========== DRY RUN：只列出计划，不下载 / 不写文件 / 不输出视频流 ==========")
    sc = speed_cfg(cfg)
    logger.info(f"链接数: {len(urls)} | 并行线程: {workers} | "
                f"输出: {'stdout 流' if stdout_mode else '落盘'} | "
                f"--minutes: {cfg.get('clip_minutes')} | "
                f"--allow-clip: {bool(cfg.get('allow_clip'))}")
    if sc.get("enabled", True):
        logger.info(f"[极速] 预计单文件 {int(sc.get('parallel_ranges',6))} 块 Range 并发"
                    f"（上限 {int(sc.get('max_parallel_ranges',12))}，每块 ≥"
                    f"{float(sc.get('min_part_mb',1))}MB） | "
                    f"解析 {int(sc.get('resolver_workers',2))} 线程 / "
                    f"下载 {workers} 线程 | 连接复用="
                    f"{'开' if sc.get('keep_alive',True) else '关'} | "
                    f"多CDN={'开' if sc.get('multi_cdn',True) else '关'} | "
                    f"302直连缓存 {int(sc.get('final_url_cache_sec',300))}s | "
                    f"sendfile={'开' if sc.get('sendfile_stdout',True) else '关'}")
    else:
        logger.info("[极速] 已用 --no-speed 关闭，回到单连接串行下载")
    logger.info("总时长将在运行时从 .xgplayer-time .time-duration 读取，"
                "作为 --minutes 的下限（不能低于视频时长）")
    pc = photo_cfg(cfg)
    if pc.get("enabled", True):
        mode = str(pc.get("merge", "none")).lower()
        merge_desc = {"none": "逐张保存（不合并）", "long": "竖拼长图",
                      "pdf": "多页 PDF", "video": "幻灯片 MP4"}.get(mode, mode)
        logger.info(f"[图文] 运行时自动判定图文/视频；图文最多 "
                    f"{int(pc.get('max_photos', 50))} 张 / 翻页 "
                    f"{int(pc.get('carousel_steps', 24))} 次 / 过滤 <"
                    f"{int(pc.get('min_photo_kb', 20))}KB 头像UI / "
                    f"合并={merge_desc}（--merge-photos 可改）")
        if pc.get("dom_collect", True):
            inc = "/".join([str(x) for x in (pc.get("dom_include") or [])]
                           + [str(x) for x in (pc.get("dom_extra_include") or [])])
            exc = "/".join(str(x) for x in (pc.get("dom_exclude") or []))
            logger.info(f"[图文] DOM 收集：img.currentSrc||src -> 含 {inc} / "
                        f"排除 {exc} / Set 去重 / 每翻一页快照 / "
                        "成品签名 URL 直接 GET（无需 a_bogus，不触发播放）")
            logger.info("[图文] 链路：spoofed_context_kwargs PC 指纹 + config.json "
                        "登录 Cookie 注入 -> 短链 302 到 /note/ 作品页 -> "
                        "SPA 渲染 <img> -> 翻页触发懒加载 -> 逐轮快照")
            logger.info(f"[图文] DOM-only={'开' if pc.get('dom_only', True) else '关'}"
                        f"（默认只用 <img> 成品签名 URL；DOM 为空时"
                        f"{'仍会自动回退网络层' if pc.get('dom_allow_network_fallback', True) else '不回退'}）")
        else:
            logger.info("[图文] DOM 收集已关闭（--no-dom-photos），仅用网络响应监听")
        if stdout_mode and mode == "none" and pc.get("stdout_requires_merge", True):
            logger.warning("[图文] 若命中图文作品，默认 stdout 单流会要求先用 "
                           "--merge-photos long|pdf|video 合并，或改用 -d DIR")
    else:
        logger.info("[图文] 已用 --no-photos 关闭，只处理视频作品")
    multi = bool(cfg.get("output_file")) and len(urls) > 1
    for i, u in enumerate(urls, 1):
        note = ""
        dest = None
        if cfg.get("output_file"):
            raw = cfg["output_file"]
            p = Path(raw)
            suffix = p.suffix or ".mp4"
            head = raw[: len(raw) - len(p.name)] if p.name else ""
            dest = f"{head}{p.stem}_{i}{suffix}" if multi else raw
        elif not stdout_mode:
            note = (f" -> {cfg['download_dir']}/<标题或前2字>_<aweme_id>.mp4"
                    "（视频）或 <base>_01.jpg...（图文）；命名待嗅探后确定")
        if dest:
            status, size, reason = quick_check_existing(dest, cfg, logger)
            action = {"complete": "SKIP（已完整，直接跳过）",
                      "partial": f"RESUME（不完整：{reason[:60]}，从 {size} 字节续传）",
                      "missing": "DOWNLOAD（全新下载）"}[status]
            note = f" -> {dest} [{action}]"
        elif stdout_mode:
            note = " -> stdout 流（先完整校验再吐字节；不合法则写出 0 字节）"
        logger.info(f"[{i}/{len(urls)}] {u}{note}")
    logger.info("========== DRY RUN 结束：以上均未执行 ==========")


def run(cfg: dict, urls: List[str], logger: logging.Logger,
        dry_run: bool = False) -> None:
    dc = download_cfg(cfg)
    sc = speed_cfg(cfg)
    if dry_run:
        dry_run_report(cfg, urls, logger)
        return

    stdout_mode = bool(cfg.get("stdout_mode"))
    # stdout 是单一字节流，必须串行；落盘模式才并行
    workers = 1 if stdout_mode else max(1, int(dc.get("max_workers", 4)))
    if stdout_mode:
        logger.info("标准输出模式：日志固定写入 stderr / 日志文件；"
                    "并行度强制为 1，避免多段二进制交错")
        logger.info("标准输出模式：已自动关闭失败重试，避免重复写出污染数据流")
        if len(urls) > 1:
            policy = str(cfg.get("stdout_multi_links", "reject")).lower()
            forced = "（已用 -f 强制放行）" if cfg.get("force") else ""
            logger.warning(
                f"⚠ 警告{forced}：{len(urls)} 个链接将被【直接字节拼接】成单一 stdout 流，"
                "直接拼接的 MP4 通常只能播放第一段，ffplay/ffmpeg 会一路报 "
                "`partial file`。强烈建议改用 -d DIR 逐个落盘；"
                + ("当前为 -f 强制拼接。" if cfg.get("force") else
                   "默认策略已是 reject，如需放行把 stdout_multi_links 设为 'warn'。"))
    else:
        if sc.get("enabled", True):
            logger.info(f"[极速] P0 连接复用/大块读({'%d' % int(sc.get('chunk_size_kb',512))}KB) / "
                        f"P1 单文件 {int(sc.get('parallel_ranges',6))} 块 Range 并发 / "
                        f"P2 多CDN分流={'开' if sc.get('multi_cdn',True) else '关'} / "
                        f"P3 sendfile+轻量ffprobe")
        logger.info(f"[并行] 落盘模式，{workers} 个工作线程；"
                    "已完整文件直接跳过、不完整文件断点续传；"
                    "固定短延迟重试，不做指数退避")

    total = len(urls)
    multi_output = bool(cfg.get("output_file")) and total > 1
    if multi_output:
        logger.info(f"-o PATH 收到 {total} 个链接，自动加序号避免互相覆盖")

    tasks = []
    for i, u in enumerate(urls, 1):
        per_cfg = dict(cfg)
        dest_note = ""
        if multi_output:
            raw = cfg["output_file"]
            p = Path(raw)
            suffix = p.suffix or ".mp4"
            head = raw[: len(raw) - len(p.name)] if p.name else ""
            numbered = f"{head}{p.stem}_{i}{suffix}"
            per_cfg["output_file"] = numbered
            dest_note = f" -> {numbered}"
        # P0 极速模式：关闭链接间随机防检测延迟（抖动只保留在解析阶段）
        if sc.get("enabled", True) and (
                workers > 1 or sc.get("no_inter_link_delay", True)):
            per_cfg["_no_delay"] = True
        tasks.append((i, u, per_cfg, dest_note))

    retries = 1 if stdout_mode else max(1, int(cfg.get("retry", 3)))
    fixed_delay = float(dc.get("fixed_retry_delay_sec", 1.0))
    ok_count = 0
    lock = __import__("threading").Lock()

    def execute(task):
        nonlocal ok_count
        i, u, per_cfg, dest_note = task
        logger.info(f"[{i}/{total}] 处理: {u}{dest_note}")
        success = False
        for attempt in range(1, retries + 1):
            try:
                if _worker_resolve_and_download(u, per_cfg, logger):
                    success = True
                    break
            except Exception as e:
                logger.error(f"[{i}/{total}] 工作线程异常: {e}")
            if attempt < retries:
                # 固定短延迟，刻意不做指数退避（避免「指数式」等待/重复下载）
                logger.warning(f"[{i}/{total}] 第 {attempt}/{retries} 次失败，"
                               f"固定 {fixed_delay}s 后重试 {u} ...")
                time.sleep(fixed_delay)
        with lock:
            if success:
                ok_count += 1
        if not success:
            if stdout_mode:
                logger.error(f"最终失败: {u}；该链接未向 stdout 写出任何字节"
                             "（校验不通过的文件一律丢弃），此前已写出的链接不受影响")
            else:
                logger.error(f"最终失败: {u}（未产出文件，.part 已清理）")
        if not stdout_mode and not per_cfg.get("_no_delay"):
            delay = random.uniform(cfg["min_delay_sec"], cfg["max_delay_sec"])
            logger.debug(f"[{i}/{total}] 随机延迟 {delay:.1f}s")
            time.sleep(delay)
        return success

    use_pipeline = (not stdout_mode and workers > 1 and len(tasks) > 1
                    and sc.get("enabled", True) and sc.get("pipeline_resolve", True))
    if use_pipeline:
        ok_count = _pipeline_run(cfg, tasks, logger, workers, retries,
                                 fixed_delay, total)
    elif workers == 1:
        for t in tasks:
            execute(t)
    else:
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            futures = [ex.submit(execute, t) for t in tasks]
            for f in concurrent.futures.as_completed(futures):
                try:
                    f.result()
                except Exception as e:
                    logger.error(f"并行任务异常: {e}")

    logger.info(f"完成: 成功 {ok_count}/{total}")


def main():
    parser = argparse.ArgumentParser(
        description="抖音作品下载器：无参运行时不显示参数，直接从标准输入等待链接列表，"
                    "Ctrl+D 结束后把视频二进制流写到标准输出；只有 -h/--help 才显示参数说明。"
                    "（纯链接或抖音分享文案均可）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("-d", "--dir",
                        help="输出目录；指定后改为落盘模式，覆盖默认的 stdout 流")
    parser.add_argument("-o", "--output",
                        help="输出文件路径（不接受目录，目录请用 -d）；传 '-' 表示 "
                             "stdout 流（同默认）。不指定 -o / -d 时默认即为 stdout 流")
    parser.add_argument("-f", "--force", action="store_true",
                        help="输出端是终端时仍强制写出二进制流（终端会刷乱码）")
    parser.add_argument("-c", "--config", default="config.json", help="配置文件路径")
    parser.add_argument("--no-headless", action="store_true", help="关闭无头模式，显示浏览器窗口")
    parser.add_argument("--headless", action="store_true", help="强制无头模式（默认）")
    parser.add_argument("--min-size", type=float, help="视频最小体积(MB)，覆盖配置")
    parser.add_argument("--max-refresh", type=int, help="最大页面刷新次数，覆盖配置")
    parser.add_argument("--no-follow-redirects", action="store_true",
                        help="关闭自动强制跟随重定向（默认开启）")
    parser.add_argument("--max-redirects", type=int,
                        help="单次请求最大重定向跳数，覆盖配置")
    parser.add_argument("--ua", help="覆盖整条 User-Agent（默认按版本链自动拼装）")
    parser.add_argument("--os-name",
                        help="覆盖伪装操作系统名（默认 Windows 11 24H4）")
    parser.add_argument("--client-version",
                        help="一键更新客户端版本(如 8.7.1)：同步 UA、UA-CH 与 Electron "
                             "注入里的版本号；可与 --ua 叠加，--ua 优先")
    parser.add_argument("urls", nargs="*",
                        help="直接指定 1 个或多个 URL（建议用单/双引号包起来）。"
                             "可省略协议头，只写 v.douyin.com/xxx/ 或 www.douyin.com/video/xxx；"
                             "给了位置参数就不再等待 stdin")
    parser.add_argument("--minutes", type=float, metavar="N",
                        help="指定只要下前 N 分钟；会重封装更新 MP4 头部并补结束。"
                             "默认不能低于播放器 time-duration 显示的总时长，"
                             "低于时自动提升到完整时长")
    parser.add_argument("--allow-clip", action="store_true",
                        help="显式允许 --minutes 低于视频总时长（会截短，慎用）")
    parser.add_argument("--workers", type=int,
                        help="落盘模式并行下载线程数（默认取 download.max_workers）")
    parser.add_argument("--dry-run", action="store_true",
                        help="只列出计划：链接、目标文件、SKIP/RESUME/DOWNLOAD、"
                             "并行度与时长下限；不下载、不写文件、不输出视频流")
    parser.add_argument("--force-redownload", action="store_true",
                        help="忽略『已完整直接跳过』，强制重新下载")
    parser.add_argument("--no-speed", action="store_true",
                        help="关闭极速引擎，回到单连接串行下载（P0~P3 全关）")
    parser.add_argument("--ranges", type=int, metavar="N",
                        help="单个文件的并发 Range 块数（默认 speed.parallel_ranges）")
    parser.add_argument("--no-pipeline", action="store_true",
                        help="关闭解析/下载两级流水线，每个链接自己开浏览器")
    parser.add_argument("--no-multi-cdn", action="store_true",
                        help="关闭多 CDN 域名分流（只吃主 URL）")
    parser.add_argument("--ffprobe-full", action="store_true",
                        help="ffprobe 用全量 -count_packets 而非轻量格式探测")
    parser.add_argument("--no-keep-alive", action="store_true",
                        help="关闭连接复用，每块新建连接")
    parser.add_argument("--merge-photos", choices=["none", "long", "pdf", "video"],
                        metavar="MODE",
                        help="图文作品合并方式：none=逐张保存(默认) / long=竖拼长图 / "
                             "pdf=多页PDF / video=ffmpeg幻灯片MP4。"
                             "stdout 模式下必须选非 none 才会输出单文件")
    parser.add_argument("--photo-seconds", type=float, metavar="N",
                        help="video 合并模式下每张图停留秒数（默认 3.0）")
    parser.add_argument("--no-photos", action="store_true",
                        help="关闭图文作品支持，只处理视频（回到旧行为）")
    parser.add_argument("--no-dom-photos", action="store_true",
                        help="关闭 DOM <img> 收集通道，仅用网络响应监听收集图片")
    parser.add_argument("--photo-dom-only", action="store_true",
                        help="强制开启 DOM-only（默认已开）：图文严格只用 <img> 的 "
                             "currentSrc 成品签名 URL，不混入网络层 response 地址")
    parser.add_argument("--allow-network-photos", action="store_true",
                        help="关闭 DOM-only，允许把网络层 response 监听到的图片 "
                             "地址混入候选（DOM 仍优先）")
    parser.add_argument("--photo-domain", action="append", default=[],
                        metavar="KW",
                        help="追加 DOM 收集允许的图片 CDN 关键词（可重复，如 byteimg）")
    parser.add_argument("--photo-exclude", action="append", default=[],
                        metavar="KW",
                        help="追加 DOM 收集排除关键词（可重复，如 200x200）")
    parser.add_argument("--photo-list", "--list-photos", action="store_true",
                        help="不下载：stdin/位置参数给作品链接，输出图集图片 URL 清单"
                             "（纯文本，日志走 stderr；-o PATH 可写文件）")
    parser.add_argument("--photo-list-format", choices=["plain", "json", "null"],
                        default="plain", metavar="FMT",
                        help="清单格式：plain=每行一URL(多作品用 # 分组) / "
                             "json=结构化 / null=\\0 分隔(给 xargs -0)")
    parser.add_argument("--photo-urls", action="store_true",
                        help="把 stdin 强制当作图片 CDN 成品直链清单直接下载"
                             "（自动识别已默认开启）")
    parser.add_argument("--photo-list-base", metavar="NAME",
                        help="stdin 图片直链清单落盘时的文件名前缀（默认 photo_list）")
    parser.add_argument("--login", action="store_true",
                        help="登录模式：打开有头浏览器，人工登录抖音后立刻抓取最新 Cookie "
                             "写回 config.json；也可直接写位置参数 login")
    parser.add_argument("--login-timeout", type=int, metavar="SEC",
                        help="登录模式等待人工登录的秒数（默认 300）")
    parser.add_argument("--clear-cookies", action="store_true",
                        help="清除 config.json 里已保存的登录态 Cookie")
    parser.add_argument("--no-cookie-inject", action="store_true",
                        help="本次运行不自动注入已保存的 Cookie")
    parser.add_argument("--cookie-to-download", action="store_true",
                        help="把登录 Cookie 也加到视频下载请求头（默认关闭，避免外发 CDN）")
    args = parser.parse_args()
    # 清单模式是纯文本输出，不受「stdout 是终端就拒绝二进制流」约束
    photo_list_mode = bool(args.photo_list)

    cfg = load_config(args.config)
    if args.dir:
        cfg["download_dir"] = args.dir
    if args.no_headless:
        cfg["headless"] = False
    if args.headless:
        cfg["headless"] = True
    # 用 is not None，允许 --min-size 0 / --max-refresh 0 这类合法零值
    if args.min_size is not None:
        cfg["video_select"]["min_content_length_mb"] = args.min_size
    if args.max_refresh is not None:
        cfg["video_select"]["max_page_refresh"] = args.max_refresh
    if args.no_follow_redirects:
        cfg["redirect"]["follow"] = False
    if args.max_redirects is not None:
        cfg["redirect"]["max_redirects"] = max(1, args.max_redirects)
    if args.os_name:
        cfg["client_spoof"]["os_name"] = args.os_name
    # 一键升级版本：先同步版本链并重建 UA，--ua 最后覆盖（用户显式优先）
    if args.client_version:
        cv = args.client_version
        cfg["client_spoof"]["client_version"]["douyin"] = cv
        cfg["client_spoof"]["client_version"]["aweme_pc_client"] = cv
        cfg["user_agent"] = build_pc_ua(spoof_cfg(cfg))
    if args.ua:
        cfg["user_agent"] = args.ua
    if args.minutes is not None:
        cfg["clip_minutes"] = args.minutes
    cfg["allow_clip"] = bool(args.allow_clip)
    if args.workers is not None:
        cfg["download"]["max_workers"] = max(1, args.workers)
    if args.force_redownload:
        cfg["download"]["skip_complete_files"] = False
    if args.no_speed:
        cfg["speed"]["enabled"] = False
    if args.ranges is not None:
        cfg["speed"]["parallel_ranges"] = max(1, args.ranges)
    if args.no_pipeline:
        cfg["speed"]["pipeline_resolve"] = False
    if args.no_multi_cdn:
        cfg["speed"]["multi_cdn"] = False
    if args.ffprobe_full:
        cfg["speed"]["ffprobe_light"] = False
    if args.no_keep_alive:
        cfg["speed"]["keep_alive"] = False
    if args.no_dom_photos:
        cfg["photos"]["dom_collect"] = False
    if args.photo_domain:
        cfg["photos"]["dom_extra_include"] = (
            list(cfg["photos"].get("dom_extra_include") or []) + args.photo_domain)
    if args.photo_exclude:
        cfg["photos"]["dom_exclude"] = (
            list(cfg["photos"].get("dom_exclude") or []) + args.photo_exclude)
    if args.merge_photos:
        cfg["photos"]["merge"] = args.merge_photos
    if args.photo_seconds is not None:
        cfg["photos"]["merge_video_seconds"] = max(0.2, args.photo_seconds)
    if args.no_photos:
        cfg["photos"]["enabled"] = False
    if args.login_timeout is not None:
        cfg["cookie"]["login_wait_timeout_sec"] = max(10, args.login_timeout)
    if args.no_cookie_inject:
        cfg["cookie"]["auto_inject"] = False
    if args.photo_dom_only:
        cfg["photos"]["dom_only"] = True
    if args.allow_network_photos:
        cfg["photos"]["dom_only"] = False
    if args.photo_list_base:
        cfg["photo_list_base"] = args.photo_list_base
    if args.cookie_to_download:
        cfg["cookie"]["inject_to_download"] = True

    # 输出目标判定：显式 -o - 或「完全没给 -o / -d」都走 stdout 流（默认）
    explicit_sink = (args.output is not None) or (args.dir is not None)
    stdout_mode = (args.output == "-") or (not explicit_sink)
    cfg["stdout_mode"] = stdout_mode
    cfg["output_file"] = None if stdout_mode else args.output
    cfg["force"] = bool(args.force)

    logger = setup_logger(cfg.get("log_file"))

    # 伪装自检：版本链 / UA / 操作系统指纹必须自洽，否则更容易触发风控
    check_version_consistency(cfg, logger)

    # 登录 / 清 Cookie：在终端保护与 stdin 等待之前短路，不输出任何视频字节
    login_mode = bool(args.login) or (
        len(args.urls) == 1 and args.urls[0].strip().lower() == "login")
    if args.clear_cookies:
        sys.exit(0 if clear_cookies_in_config(args.config, logger) else 1)
    if login_mode:
        extra_urls = [u for u in args.urls if u.strip().lower() != "login"]
        login_url = (normalize_loose_url(extra_urls[0]) if extra_urls
                     else str(cookie_cfg(cfg).get("login_page")))
        sys.exit(0 if do_login(cfg, args.config, logger, login_url) else 1)

    # -o 只接受文件路径；末尾带分隔符或已存在的目录，明确让用户改用 -d
    if args.output and args.output != "-":
        if args.output.endswith(("/", "\\")) or Path(args.output).is_dir():
            logger.error("-o 需要文件路径；若要输出到目录，请用 -d DIR")
            sys.exit(2)

    if args.output is not None and args.dir is not None:
        logger.warning("-o 与 -d 同时指定，-d 将被忽略；输出以 -o 为准")

    if args.force and not stdout_mode:
        logger.warning("-f 仅对标准输出流模式生效，当前为落盘模式，已忽略")

    # 终端保护（第一段）：只有「用户要手敲 stdin」的交互场景才在读输入前拒绝，
    # 避免白敲一堆链接。stdin 是管道/重定向时先读出来再判——因为 stdin 可能
    # 是图片 CDN 直链清单，那种模式自动落盘/合并输出单文件，不写裸二进制。
    interactive_stdin = sys.stdin.isatty() and not args.urls
    if (stdout_mode and not args.dry_run and sys.stdout.isatty()
            and not args.force and not photo_list_mode and interactive_stdin):
        logger.error("当前输出端是终端，如果想要强制输出，请用 -f；"
                     "若要下载到文件，请用 -d DIR 或 -o PATH")
        sys.exit(2)

    # 给了位置参数就不再等 stdin；否则照旧等 Ctrl+D / 管道输入
    stdin_text = ""
    if not args.urls:
        if args.dry_run and sys.stdin.isatty() and not photo_list_mode:
            logger.error("--dry-run 需要链接：请作为位置参数传入，或用管道/"
                         "重定向提供 stdin 链接列表")
            sys.exit(1)
        if stdout_mode and not args.dry_run and sys.stdin.isatty():
            logger.info("等待从标准输入读取链接列表，输入完成后按 Ctrl+D 结束...")
        stdin_text = sys.stdin.read()
        if not stdin_text.strip():
            logger.error("标准输入为空，请提供链接或抖音分享文案")
            sys.exit(1)

    # stdin 原文保留一份：既能当作品链接列表，也能直接当图片 URL 清单
    raw_text = "\n".join([safe_text(t) for t in (args.urls or [])])
    if stdin_text:
        raw_text += ("\n" if raw_text else "") + safe_text(stdin_text)

    # `# <作品URL>` 是 --photo-list 多作品输出的分组标题，不是待下载的作品链接。
    # 只剔除「整行恰好是 # + 一个 URL」的行，避免误伤 "#话题 https://..." 这类
    # 正常分享文案。位置参数同理过滤。
    group_title = re.compile(r"^\s*#\s*https?://\S+\s*$")
    link_text = "\n".join(
        ln for ln in (stdin_text or "").splitlines()
        if not group_title.match(ln))
    link_args = [u for u in (args.urls or []) if not group_title.match(u)]
    urls = parse_url_inputs(link_args, link_text)
    photo_lines = extract_photo_url_lines(raw_text)
    photo_groups = extract_photo_url_groups(raw_text)
    direct_photo_download = (bool(photo_lines) and not photo_list_mode
                             and (args.photo_urls or not urls))

    # 终端保护（第二段）：stdin 是管道时读完后才判。图片直链清单自动落盘 /
    # 合并输出单文件，不写裸二进制，豁免保护；作品链接仍按原语义拒绝。
    if (stdout_mode and not args.dry_run and sys.stdout.isatty()
            and not args.force and not photo_list_mode
            and not direct_photo_download):
        logger.error("当前输出端是终端，如果想要强制输出，请用 -f；"
                     "若要下载到文件，请用 -d DIR 或 -o PATH")
        sys.exit(2)

    # ---- stdin -> photo list ----
    # A) stdin 本身就是图片 CDN 成品直链清单（--photo-list 且还有作品链接时
    #    交给 B 分支合并，避免把作品链接丢掉）
    if photo_lines and (args.photo_urls or not urls):
        if photo_list_mode:
            sink = open_photo_list_sink(args, logger)
            emit_photo_list([("stdin", photo_lines)],
                            args.photo_list_format, sink, logger)
            close_photo_list_sink(sink, args)
            logger.info(f"[photo-list] 已输出 {len(photo_lines)} 条图片 URL"
                        f"（格式 {args.photo_list_format}）")
            return
        if args.dry_run:
            dry_run_photo_list_report(photo_groups, cfg, logger)
            return
        if args.photo_urls and urls:
            logger.warning(f"[photo-list] --photo-urls 强制直链模式：输入里另有 "
                           f"{len(urls)} 个作品链接，本次忽略；去掉该开关即可"
                           "同时处理作品链接")
        merge = str(cfg.get("photos", {}).get("merge", "none"))
        logger.info(f"[photo-list] stdin 识别为图片直链清单：{len(photo_lines)} 张"
                    + (f"（{len(photo_groups)} 个分组）" if len(photo_groups) > 1 else ""))
        if len(photo_groups) > 1:
            # --photo-list 多作品输出的 `# 作品` 分组可直接回读，各自独立前缀。
            # 多组 = 多文件，stdout 单流会拼成垃圾，统一强制落盘。
            if cfg.get("stdout_mode"):
                logger.warning("[photo-list] 多个分组会产出多个文件，"
                               "本次强制改为落盘（stdout 单一字节流不适用）")
            all_ok = True
            for gi, (label, ps) in enumerate(photo_groups, 1):
                if not ps:
                    continue
                gcfg = dict(cfg)
                gcfg["photo_list_base"] = (
                    (safe_filename(label, max_len=60) if label else "")
                    or f"photo_list_{gi:02d}")
                gcfg["stdout_mode"] = False
                all_ok = download_photo_url_list(ps, gcfg, logger,
                                                 merge=merge,
                                                 stdout_mode=False) and all_ok
            sys.exit(0 if all_ok else 1)
        ok = download_photo_url_list(
            photo_lines, cfg, logger,
            merge=merge, stdout_mode=bool(cfg.get("stdout_mode")))
        sys.exit(0 if ok else 1)

    # B) 作品链接 -> 只解析，输出图集图片 URL 清单（不下载任何图片）
    if photo_list_mode:
        if not urls:
            logger.error("--photo-list 需要抖音作品链接，或 stdin 图片直链清单")
            sys.exit(1)
        logger.info(f"[photo-list] 只解析不下载：{len(urls)} 个作品；"
                    "日志固定走 stderr，stdout 只有清单文本")
        if args.dir and not (args.output and args.output != "-"):
            logger.info("[photo-list] 清单是单份纯文本，-d DIR 不参与；"
                        "若要写文件请用 -o PATH，否则默认写 stdout")
        results = resolve_photo_list(urls, cfg, logger)
        if photo_lines:
            # 同一批 stdin 里既有作品链接又有已抓好的成品直链：一起输出
            results.append(("stdin", photo_lines))
            logger.info(f"[photo-list] 输入另有 {len(photo_lines)} 条图片直链，"
                        "作为独立分组合并进清单")
        sink = open_photo_list_sink(args, logger)
        n_ok = emit_photo_list(results, args.photo_list_format, sink, logger)
        close_photo_list_sink(sink, args)
        total = sum(len(ps) for _w, ps in results)
        logger.info(f"[photo-list] 共输出 {total} 条图片 URL"
                    f"（{n_ok}/{len(results)} 个作品有图，格式 {args.photo_list_format}）")
        return

    if urls and photo_lines and not args.photo_urls:
        logger.warning(f"输入里另有 {len(photo_lines)} 条图片 CDN 直链，本次按作品链接处理已忽略；"
                       "若只想下载这些直链请用 --photo-urls，若只想输出清单请用 --photo-list")

    if not urls:
        logger.error("未在输入中找到任何抖音链接（支持：v.douyin.com 短链；"
                     "www.douyin.com / www.iesdouyin.com 的 video|note 作品页长链；"
                     "discover/user ...?modal_id=<id> 弹窗链接；"
                     "或直接粘贴图片 CDN 直链清单）")
        sys.exit(1)

    logger.info(f"共识别到 {len(urls)} 个链接（已按出现顺序去重）")

    # 严格策略：多链接拼接默认拒绝，-f 才放行；与终端保护保持同一套语义
    policy = str(cfg.get("stdout_multi_links", "reject")).strip().lower()
    if stdout_mode and len(urls) > 1 and policy == "reject" and not args.force:
        logger.error("标准输出模式下检测到多个链接：直接拼接的 MP4 通常只能播放第一段。"
                     "如确需拼接请用 -f 强制；若要逐个下载到文件，请用 -d DIR 或 -o PATH。")
        sys.exit(2)

    if args.dry_run:
        run(cfg, urls, logger, dry_run=True)
        return

    if stdout_mode:
        logger.info("标准输出模式：日志固定写入 stderr / 日志文件，不会混入视频流")
    run(cfg, urls, logger)



# ---- 合并自 dc.py 的 dc 子命令系统 -------------------------------------------
class DCSession:
    """一次运行的浏览器会话：注入登录 Cookie，账号 API 走 ctx.request。"""

    def __init__(self, cfg: dict, logger):
        self.cfg = cfg
        self.log = logger
        self._pw = None
        self._browser = None
        self._ctx = None
        self._page = None

    def __enter__(self):
        self._pw = sync_playwright().start()
        self._browser = _launch_browser(self._pw, self.cfg, self.log)
        self._ctx = self._browser.new_context(**spoofed_context_kwargs(self.cfg))
        inject_cookies(self._ctx, self.cfg, self.log)
        if spoof_cfg(self.cfg).get("force_navigator"):
            self._ctx.add_init_script(build_client_init_script(self.cfg))
        return self

    def __exit__(self, *exc):
        try:
            if self._browser:
                self._browser.close()
            if self._pw:
                self._pw.stop()
        except Exception:
            pass

    # ---- 请求原语 --------------------------------------------------------

    def api_get(self, path: str, params: Optional[dict] = None,
                referer: str = "https://www.douyin.com/"):
        url = f"https://www.douyin.com{path}"
        if params:
            url += ("&" if "?" in url else "?") + urllib.parse.urlencode(params)
        r = self._ctx.request.get(url, headers={"referer": referer})
        return _dc_parse_json(r, path)

    def api_post(self, path: str, params: Optional[dict] = None, data=None,
                 referer: str = "https://www.douyin.com/"):
        url = f"https://www.douyin.com{path}"
        if params:
            url += ("&" if "?" in url else "?") + urllib.parse.urlencode(params)
        headers = {"referer": referer}
        kwargs = {}
        if data is not None:
            headers["content-type"] = "application/x-www-form-urlencoded; charset=UTF-8"
            kwargs["data"] = urllib.parse.urlencode(data)
        r = self._ctx.request.post(url, headers=headers, **kwargs)
        return _dc_parse_json(r, path)

    def im_post(self, host_path: str, data: dict):
        """POST imapi.douyin.com（IM 域，跨域，带 csrf）。"""
        csrf = ""
        for c in self.cfg.get("cookies", []):
            if c.get("name") == "passport_csrf_token":
                csrf = c.get("value", "")
                break
        url = f"https://imapi.douyin.com{host_path}"
        r = self._ctx.request.post(
            url,
            headers={
                "referer": "https://www.douyin.com/",
                "content-type": "application/x-www-form-urlencoded",
                "x-csrf-token": csrf,
            },
            data=urllib.parse.urlencode(data),
        )
        return _dc_parse_json(r, host_path)

    def open_page(self, url: str):
        page = self._ctx.new_page()
        page.set_default_timeout(self.cfg.get("timeout_ms", 30000))
        page.goto(url, wait_until="domcontentloaded")
        return page

    def page_fetch(self, path_qs: str) -> dict:
        """在已登录页面内做同源 fetch：可绕过部分端点的 a_bogus 要求
        （following/list、profile/self 实测只有这条路能过）。"""
        if self._page is None:
            self._page = self.open_page("https://www.douyin.com/")
            self._page.wait_for_timeout(1500)
        return self._page.evaluate(
            """async (p) => {
                const r = await fetch(p, {headers: {referer: 'https://www.douyin.com/'}});
                return await r.json();
            }""",
            path_qs,
        )

    def page_xhr_post(self, path: str, form: dict) -> dict:
        """页面内 XHR POST：抖音前端 SDK 钩住 XHR 自动追加 a_bogus/msToken，
        用于 commit/follow 等必须签名的写接口。"""
        from urllib.parse import urlencode
        if self._page is None:
            self._page = self.open_page("https://www.douyin.com/")
            self._page.wait_for_timeout(1500)
        body = urlencode(form)
        return self._page.evaluate(
            """([p, body]) => new Promise((resolve) => {
                const xhr = new XMLHttpRequest();
                xhr.open('POST', p);
                xhr.setRequestHeader('Content-Type',
                    'application/x-www-form-urlencoded; charset=UTF-8');
                xhr.onload = () => {
                    if (!xhr.responseText.trim()) {
                        // 空响应体 + 2xx 即成功（commit/follow 实测如此）
                        resolve({status_code: (xhr.status >= 200 && xhr.status < 300)
                                                 ? 0 : xhr.status,
                                 status_msg: ''});
                    } else {
                        try { resolve(JSON.parse(xhr.responseText)); }
                        catch (e) { resolve({status_code: -1, status_msg: '非 JSON 响应'}); }
                    }
                };
                xhr.onerror = () => resolve({status_code: -1, status_msg: '网络错误'});
                xhr.send(body);
            })""",
            [path, body],
        )

    # ---- 账号信息 --------------------------------------------------------

    def self_profile(self) -> dict:
        qs = ("device_platform=webapp&aid=6383&channel=channel_pc_web"
              "&source=channel_pc_web&personal_center_strategy=1")
        d = self.page_fetch(f"/aweme/v1/web/user/profile/self/?{qs}")
        if d.get("status_code") not in (0, None, 1101):
            raise RuntimeError(
                f"获取个人信息失败: {d.get('status_msg') or d.get('status_code')}")
        return d.get("user", d)

    def self_ids(self) -> tuple:
        """返回 (uid, sec_uid)。"""
        u = self.self_profile()
        return str(u.get("uid") or u.get("short_id") or ""), u.get("sec_uid", "")


def _dc_parse_json(r, path: str) -> dict:
    if r.status != 200:
        raise RuntimeError(f"{path} -> HTTP {r.status}")
    try:
        return r.json()
    except Exception:
        raise RuntimeError(f"{path} -> 响应不是 JSON: {r.text()[:200]!r}")


# ---- dc 展示助手 -------------------------------------------------------------


def _dc_fmt_aweme(a: dict) -> str:
    """一行摘要：id | desc（简介） | @作者 | 互动数据。"""
    desc = (a.get("desc") or "").replace("\n", " ")[:60]
    author = (a.get("author") or {}).get("nickname", "?")
    stats = a.get("statistics") or {}
    bits = [str(a.get("aweme_id", "?"))]
    if desc:
        bits.append(desc)
    bits.append(f"@{author}")
    if stats:
        bits.append(f"赞{stats.get('digg_count', '?')} 评{stats.get('comment_count', '?')}"
                    f" 藏{stats.get('collect_count', '?')}")
    return " | ".join(bits)


def _dc_print_aweme_list(items: list) -> None:
    if not items:
        print("(无结果)")
    for a in items:
        print(_dc_fmt_aweme(a))


def _dc_fmt_user(u: dict) -> str:
    nick = u.get("nickname", "?")
    sec = u.get("sec_uid", "")
    bio = (u.get("signature") or "").replace("\n", " ")[:40]
    line = f"{nick} ({sec})"
    if bio:
        line += f" — {bio}"
    return line


# ---- dc user -----------------------------------------------------------------


def dc_cmd_user(args, cfg: dict, logger) -> None:
    if args.action == "login":
        login_url = str(cookie_cfg(cfg).get("login_page"))
        sys.exit(0 if do_login(cfg, args.config, logger, login_url) else 1)
    if args.action == "clear":
        sys.exit(0 if clear_cookies_in_config(args.config, logger) else 1)
    # auth：验证登录态
    raw_cookies = cfg.get("cookies", [])
    if not is_logged_in(raw_cookies):
        print("未登录（Cookie 里没有 sessionid 等登录依据）。请先运行 dc user login")
        sys.exit(2)
    saved_at = cfg.get("cookies_saved_at", "")
    print(f"Cookie 登录依据存在：{len(raw_cookies)} 条（保存于 {saved_at or '未知时间'}）")
    with DCSession(cfg, logger) as s:
        u = s.self_profile()
    print(f"昵称:    {u.get('nickname', '?')}")
    print(f"uid:     {u.get('uid', '?')}")
    print(f"sec_uid: {u.get('sec_uid', '')}")
    print(f"粉丝:    {u.get('follower_count', '?')}  关注: {u.get('following_count', '?')}")
    print(f"获赞:    {u.get('total_favorited', '?')}")
    print("[auth] ✓ 登录态有效")


# ---- dc follow ---------------------------------------------------------------


def _dc_iter_following(s, uid: str, sec_uid: str, want: int):
    """翻页拉取关注列表。want<=0 表示拉完为止。"""
    offset, count = 0, 20
    while want <= 0 or offset < want:
        from urllib.parse import urlencode
        # 优先页面内 fetch；following/list 对签名要求时紧时松，
        # 被拒（status 8）时回退到 /follow 页面的真实 XHR 拦截
        d = s.page_fetch(
            "/aweme/v1/web/user/following/list/?" + urlencode({
                "user_id": uid, "sec_user_id": sec_uid,
                "offset": offset, "min_time": 0, "max_time": 0,
                "count": count, "source_type": 4, "is_top": 1,
            })
        )
        follows = d.get("followings") or []
        if (d.get("status_code") not in (0, None)) and not follows:
            follows = _dc_following_via_page(s, want)
            for u in follows:
                yield u
            return
        for u in follows:
            yield u
        if not d.get("has_more") or not follows:
            break
        offset += count


def _dc_following_via_page(s, want: int):
    """打开 /follow 页让抖音前端自己发带签名的 XHR，拦截响应拿关注列表；
    需要更多条时滚动列表触发下一页。"""
    box = []

    def on_resp(resp):
        if "following/list" in resp.url:
            try:
                box.append(resp.json())
            except Exception:
                pass

    page = s.open_page("https://www.douyin.com/follow?relation_type=3")
    page.on("response", on_resp)
    try:
        page.wait_for_timeout(6000)
        if want <= 0 or want > 20:
            # 滚动列表容器触发后续页
            for _ in range((max(want, 100) + 19) // 20 - 1):
                page.evaluate(
                    "window.scrollBy(0, 800);"
                    "const el = document.querySelector('[data-e2e=\"follow-list\"], "
                    ".follow-list, main');"
                    "if (el) el.scrollTop += 900;")
                page.wait_for_timeout(1500)
    finally:
        page.close()
    out, seen = [], set()
    for d in box:
        for u in (d.get("followings") or []):
            key = u.get("sec_uid") or u.get("uid")
            if key and key not in seen:
                seen.add(key)
                out.append(u)
    return out


def dc_cmd_follow(args, cfg: dict, logger) -> None:
    if args.action == "list":
        with DCSession(cfg, logger) as s:
            uid, sec_uid = s.self_ids()
            n = 0
            for u in _dc_iter_following(s, uid, sec_uid, args.count):
                print(_dc_fmt_user(u))
                n += 1
            if n == 0:
                print("(没有关注任何人)")
        return
    # add/del：目标为主页链接或 sec_uid
    target = args.target
    sec_uid = target if target.startswith("MS4w") else ""
    if not sec_uid and "douyin.com" in target:
        with DCSession(cfg, logger) as s:
            page = s.open_page(normalize_douyin_url(target))
            try:
                m = re.search(r"(MS4wLjABAAAA[\w-]+)", page.url)
                sec_uid = m.group(1) if m else ""
            finally:
                page.close()
    if not sec_uid:
        raise RuntimeError(f"解析不出目标的 sec_uid: {target!r}")
    with DCSession(cfg, logger) as s:
        ftype = "0" if args.action == "add" else "1"
        # commit/follow 要求签名：页面内 XHR 由抖音前端 SDK 钩子自动补 a_bogus
        d = s.page_xhr_post(
            "/aweme/v1/web/commit/follow/user/",
            {"type": ftype, "sec_user_id": sec_uid},
        )
    if d.get("status_code") == 0:
        print(f"{'已关注' if args.action == 'add' else '已取关'}: {sec_uid}")
    else:
        raise RuntimeError(f"操作失败: {d.get('status_msg') or d}")


# ---- dc 列表域：历史 / 稍后再看 / 收藏 / 合集 / 消息 / 预约 -------------------


def _dc_extract_awemes(d: dict) -> list:
    """各列表接口的条目字段名不一，统一提取 aweme 数组。"""
    for key in ("aweme_list", "aweme_list_str", "videos", "aweme_details", "items"):
        if isinstance(d.get(key), list):
            out = []
            for it in d[key]:
                if isinstance(it, dict) and isinstance(it.get("aweme"), dict):
                    out.append(it["aweme"])  # watchlater 的 items 是包装层
                else:
                    out.append(it)
            return out
    return []


def dc_cmd_history(args, cfg: dict, logger) -> None:
    with DCSession(cfg, logger) as s:
        cursor, pages = 0, 0
        while pages < args.pages:
            d = s.api_get("/aweme/v1/web/history/read/",
                          {"max_cursor": cursor, "count": 20})
            items = _dc_extract_awemes(d)
            if not items:
                dates = d.get("aweme_date") or {}
                if dates and pages == 0:
                    print("(该接口返回 记录id -> 最后观看时间 表)")
                    for aid, ts in sorted(dates.items(), key=lambda kv: -kv[1])[:20]:
                        print(f"{aid}  {time.strftime('%m-%d %H:%M', time.localtime(ts / 1000))}")
                    return
                break
            _dc_print_aweme_list(items)
            if not d.get("has_more"):
                break
            cursor = d.get("max_cursor") or d.get("next_cursor") or cursor + 20
            pages += 1


def dc_cmd_watchlater(args, cfg: dict, logger) -> None:
    with DCSession(cfg, logger) as s:
        cursor, pages = 0, 0
        while pages < args.pages:
            d = s.api_get("/aweme/v1/web/watchlater/list/",
                          {"offset": cursor, "list_type": 0, "operate_type": 0})
            items = _dc_extract_awemes(d)
            _dc_print_aweme_list(items)
            if not d.get("has_more") or not items:
                break
            cursor += len(items)
            pages += 1


def dc_cmd_favorite(args, cfg: dict, logger) -> None:
    with DCSession(cfg, logger) as s:
        _, sec_uid = s.self_ids()
        cursor, pages = 0, 0
        while pages < args.pages:
            from urllib.parse import urlencode
            d = s.page_fetch("/aweme/v1/web/aweme/favorite/?" + urlencode(
                {"sec_user_id": sec_uid, "max_cursor": cursor, "min_cursor": 0,
                 "whale_cut_token": "", "cut_version": 1, "count": 18,
                 "publish_video_strategy_type": 2}))
            items = _dc_extract_awemes(d)
            _dc_print_aweme_list(items)
            if not d.get("has_more") or not items:
                break
            cursor = d.get("max_cursor") or cursor
            pages += 1


def dc_cmd_collection(args, cfg: dict, logger) -> None:
    """dc collection            列出我的合集
       dc collection view <id>  看某个合集里的视频"""
    if args.action == "view":
        with DCSession(cfg, logger) as s:
            cursor, pages = 0, 0
            while pages < args.pages:
                d = s.api_get("/aweme/v1/web/mix/aweme/",
                              {"mix_id": args.mix_id, "cursor": cursor, "count": 20})
                items = _dc_extract_awemes(d)
                _dc_print_aweme_list(items)
                if not d.get("has_more") or not items:
                    break
                cursor = d.get("cursor") or cursor + len(items)
                pages += 1
        return
    with DCSession(cfg, logger) as s:
        cursor, pages = 0, 0
        while pages < args.pages:
            d = s.api_get("/aweme/v1/web/mix/listcollection/",
                          {"cursor": cursor, "count": 20})
            mixes = d.get("mix_infos") or d.get("mixes") or d.get("mix_list") or []
            if not mixes:
                print("(无合集)")
                break
            for m in mixes:
                print(f"{m.get('mix_id', '?')}  {m.get('mix_name', '?')}  "
                      f"共{m.get('mix_count', '?')}个")
            if not d.get("has_more"):
                break
            cursor = d.get("cursor") or cursor + len(mixes)
            pages += 1


def dc_cmd_message(args, cfg: dict, logger) -> None:
    """消息列表（IM 域，实验性：imapi 可能要求 WebSocket / 额外签名）。"""
    with DCSession(cfg, log := logger) as s:
        try:
            d = s.im_post("/v1/stranger/get_conversation_list",
                          {"cursor": "0", "size": "20", "box_type": "0", "flag": "1"})
        except RuntimeError as e:
            print(f"消息列表暂不可用（{e}）；IM 走独立通道（WebSocket/签名），"
                  f"属实验性功能")
            sys.exit(2)
        convs = (d.get("data") or {}).get("conversation_list") or []
        if not convs and d.get("status_code") not in (0, None):
            raise RuntimeError(
                f"IM 接口返回: {d.get('status_msg') or d.get('status_code')} "
                f"（imapi 可能要求 WebSocket/额外签名，实验性功能）")
        for c in convs:
            cor = c.get("correlation") or {}
            person = (cor.get("person") or {})
            print(f"{person.get('nickname', person.get('sec_uid', '?'))}  "
                  f"{str(c.get('content', ''))[:40]}")
        if not convs:
            print("(没有会话)")


def dc_cmd_reserve(args, cfg: dict, logger) -> None:
    """我的预约（直播预约，实验性）。"""
    with DCSession(cfg, logger) as s:
        for path in ("/aweme/v1/web/livestream/reserve/list/",
                     "/webcast/web/reserve/list/"):
            try:
                d = s.api_get(path, {"offset": 0, "count": 20})
            except RuntimeError:
                continue
            reserves = (d.get("reserve_list")
                        or (d.get("data") or {}).get("reserve_list"))
            if d.get("status_code") in (0, None) and isinstance(reserves, list):
                for r in reserves:
                    st = r.get("start_time") or 0
                    print(f"{r.get('reserve_id', '?')}  {r.get('title', '')}  "
                          + (f"开始: {time.strftime('%m-%d %H:%M', time.localtime(st))}"
                             if st else ""))
                if not reserves:
                    print("(没有预约)")
                return
    print("预约接口未能确认（实验性），可提供抓包请求补端点。")


# ---- dc download：核心下载功能降级为子命令 -------------------------------------


def dc_cmd_download(args, cfg: dict, logger) -> None:
    """download video <urls...> 走主脚本极速视频引擎；
       download photo <urls...> 复用主脚本完整图集引擎（合并自 dc.py 的能力）。"""
    if args.kind == "video":
        cfg["download_dir"] = args.dir or cfg.get("download_dir") or "./downloads"
        cfg["stdout_mode"] = False
        cfg["output_file"] = None
        cfg["force"] = False
        urls = parse_url_inputs(args.urls, "")
        if not urls:
            logger.error("未在输入中找到任何抖音链接")
            sys.exit(1)
        run(cfg, urls, logger)
        return

    # photo：不再用 dc.py 的裸 urlopen，改走主脚本完整图集引擎：
    # DOM 快照 + 响应嗅探双通道 -> 魔数/截断校验 -> 并发原子落盘 -> 可选合并
    cfg = dict(cfg)
    cfg["photos"] = dict(photo_cfg(cfg))
    if getattr(args, "merge_photos", None):
        cfg["photos"]["merge"] = args.merge_photos
    cfg["download_dir"] = args.dir or cfg.get("download_dir") or "./downloads"
    cfg["stdout_mode"] = False
    cfg["output_file"] = None
    urls = parse_url_inputs(args.urls, "")
    if not urls:
        logger.error("未在输入中找到任何抖音链接")
        sys.exit(1)
    with DCSession(cfg, logger) as sess:
        for u in urls:
            page = sess.open_page(normalize_douyin_url(u))
            try:
                collector: "OrderedDict[str, dict]" = OrderedDict()
                page.on("response",
                        lambda r, c=collector: collect_photo_response(r, c, cfg, logger))
                try:
                    page.reload(wait_until="domcontentloaded")
                except Exception:
                    pass
                photo_urls = sniff_photo_urls(page, collector, cfg, logger,
                                              cfg.get("interaction", {}))
                if not photo_urls:
                    logger.warning(f"该作品没有解析到图集图片: {u}")
                    continue
                title = get_title(page, logger)
                aweme_id = extract_aweme_id(page.url, page, logger) or short_url_hash(u)
                fn = cfg.get("filename", {})
                base = safe_filename(
                    title, aweme_id=aweme_id,
                    max_len=int(fn.get("max_len", 80)),
                    prefix_chars=int(fn.get("unparsable_prefix_chars", 2)),
                    separator=str(fn.get("separator", "_")),
                    append_id_to_normal=bool(fn.get("append_id_to_normal_title", True)))
                job = {
                    "kind": "photos", "short_url": u, "photo_urls": photo_urls,
                    "headers": build_request_headers(cfg),
                    "base": base, "title": title, "aweme_id": aweme_id, "cfg": cfg,
                }
                ok = deliver_photos(job, logger)
                print(f"{'已保存图集' if ok else '图集下载失败'}: "
                      f"{os.path.join(cfg['download_dir'], base)}"
                      f"（{len(photo_urls)} 张，合并={cfg['photos'].get('merge', 'none')}）")
            finally:
                page.close()


def _dc_fetch_binary(url: str, dest: str, cfg: dict) -> None:
    """图片直连下载：带请求头 GET，原子落盘；不走视频引擎（它校验 MP4 头）。"""
    import urllib.request
    hdrs = dict(build_request_headers(cfg))
    hdrs["referer"] = "https://www.douyin.com/"
    tmp = dest + ".tmp"
    req = urllib.request.Request(url, headers=hdrs)
    with urllib.request.urlopen(req, timeout=30) as r, open(tmp, "wb") as f:
        f.write(r.read())
    os.replace(tmp, dest)


# ---- dc view：TUI 简介 + 自动调播放器 ------------------------------------------


def _find_player() -> Optional[str]:
    for p in ("mpv", "vlc", "celluloid", "ffplay", "xdg-open"):
        if shutil.which(p):
            return p
    return None


def _tui_show(desc: str, meta: list) -> None:
    """极简 TUI：把简介与元信息画进边框，等待用户回车后进入播放。"""
    rows = [f"简介: {line}" for line in desc.split("\n")] + [""] + meta
    width = min(max(len(r) for r in rows) + 4, shutil.get_terminal_size().columns - 2)
    print("┌" + "─" * width + "┐")
    for r in rows:
        print("│ " + r.ljust(width - 2)[: width - 2] + " │")
    print("└" + "─" * width + "┘")
    try:
        input("回车开始播放（Ctrl+C 退出）...")
    except (EOFError, KeyboardInterrupt):
        print()
        sys.exit(0)


def dc_cmd_view(args, cfg: dict, logger) -> None:
    """dc view <url>：TUI 显示视频简介，下载到临时文件后自动调播放器播放。"""
    urls = parse_url_inputs([args.url], "")
    if not urls:
        logger.error("未在输入中找到抖音链接")
        sys.exit(1)
    # 1) 解析简介与元信息（轻量：只开页面读 DOM，不嗅探视频流）
    with DCSession(cfg, logger) as s:
        page = s.open_page(normalize_douyin_url(urls[0]))
        try:
            title = get_title(page, logger)
            desc = page.evaluate(
                "document.querySelector('[data-e2e=\\'video-desc\\'] , "
                "meta[name=\\'description\\']')?.content || ''")
            author = page.evaluate(
                "document.querySelector('[data-e2e=\\'video-author\\']')"
                "?.innerText || ''")
            stats = page.evaluate("""
                () => {
                    const grab = (sel) =>
                        document.querySelector(sel)?.innerText?.trim() || '';
                    return {digg: grab('[data-e2e="video-player-digg"]'),
                            comment: grab('[data-e2e="video-player-comment"]'),
                            collect: grab('[data-e2e="video-player-collect"]')};
                }
            """)
        finally:
            page.close()
    if not desc:
        desc = title
    meta = [f"作者: {author or '?'}",
            f"数据: 赞 {stats.get('digg', '?')}  评论 {stats.get('comment', '?')}"
            f"  收藏 {stats.get('collect', '?')}",
            f"链接: {urls[0]}"]
    _tui_show(desc, meta)
    # 2) 下载到临时文件（走 stdout 引擎 -> 临时文件，播完即删）
    player = _find_player()
    tmp_dir = tempfile.mkdtemp(prefix="dc-view-")
    video_tmp = os.path.join(tmp_dir, "video.mp4")
    cfg2 = dict(cfg)
    cfg2.update(stdout_mode=False, output_file=video_tmp, force=False,
                download_dir=tmp_dir)
    logger.info(f"正在解析并下载到临时文件 {video_tmp} ...")
    run(cfg2, urls, logger)
    if not os.path.exists(video_tmp) or os.path.getsize(video_tmp) < 1024:
        logger.error("临时视频下载失败或为空")
        shutil.rmtree(tmp_dir, ignore_errors=True)
        sys.exit(1)
    # 3) 自动调播放器；退出后清理临时目录
    if not player:
        logger.warning("系统里没有找到 mpv/vlc/ffplay，视频保留在: " + video_tmp)
        print(video_tmp)
        return
    logger.info(f"调用播放器: {player}")
    try:
        if player == "mpv":
            subprocess.run(["mpv", "--force-window", video_tmp], check=False)
        else:
            subprocess.run([player, video_tmp], check=False)
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


# ---- dc 参数分发 ---------------------------------------------------------------

DC_SUBCOMMANDS = {
    "download": ("核心下载功能（video/video 流 / photo 图集）",
                 [("kind", ["video", "photo"], "下载类型"),
                  ("urls", dict(nargs="+", metavar="URL"), None)]),
}


def dc_main(argv=None) -> None:
    argv = list(sys.argv[1:] if argv is None else argv)
    parser = argparse.ArgumentParser(
        prog="dc", description="dc — douyin cli（抖音命令行客户端）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)

    # download video|photo <urls...>
    p_dl = sub.add_parser("download", help="下载作品（video=视频, photo=图集）")
    p_dl.add_argument("kind", choices=["video", "photo"], help="下载类型")
    p_dl.add_argument("urls", nargs="+", metavar="URL",
                      help="作品链接（支持 v.douyin.com 短链与分享文案）")
    p_dl.add_argument("-d", "--dir", help="输出目录（默认 ./downloads）")
    p_dl.add_argument("-c", "--config", default="config.json", help="配置文件路径")
    p_dl.add_argument("--no-headless", action="store_true", help="显示浏览器窗口")
    p_dl.add_argument("--merge-photos", choices=["none", "long", "pdf", "video"],
                      default=None, help="图集合并方式（覆盖 config.photos.merge）")
    p_dl.set_defaults(fn=lambda a, cfg, log: dc_cmd_download(a, cfg, log))

    # view <url>
    p_view = sub.add_parser("view", help="TUI 显示视频简介并自动调播放器播放")
    p_view.add_argument("url", metavar="URL", help="作品链接")
    p_view.add_argument("-c", "--config", default="config.json", help="配置文件路径")
    p_view.add_argument("--no-headless", action="store_true", help="显示浏览器窗口")
    p_view.set_defaults(fn=lambda a, cfg, log: dc_cmd_view(a, cfg, log))

    # user auth|login|clear
    p_user = sub.add_parser("user", help="账号域：auth 验证登录态 / login 登录 / clear 清除")
    p_user.add_argument("action", choices=["auth", "login", "clear"])
    p_user.add_argument("-c", "--config", default="config.json", help="配置文件路径")
    p_user.set_defaults(fn=lambda a, cfg, log: dc_cmd_user(a, cfg, log))

    # follow list|add|del
    p_follow = sub.add_parser("follow", help="关注域：list 列表 / add 关注 / del 取关")
    p_follow.add_argument("action", choices=["list", "add", "del"])
    p_follow.add_argument("target", nargs="?", help="add/del 的目标：主页链接或 sec_uid")
    p_follow.add_argument("--count", type=int, default=0,
                          help="list 最多显示条数（0=全部）")
    p_follow.add_argument("-c", "--config", default="config.json", help="配置文件路径")
    p_follow.set_defaults(fn=lambda a, cfg, log: dc_cmd_follow(a, cfg, log))

    # history / watchlater / favorite / message / reserve（统一 --pages）
    for name, fn, help_text in (
            ("history", dc_cmd_history, "观看历史"),
            ("watchlater", dc_cmd_watchlater, "稍后再看"),
            ("favorite", dc_cmd_favorite, "收藏/喜欢列表"),
            ("collection", dc_cmd_collection, "合集（view <id> 看合集内视频）"),
            ("message", dc_cmd_message, "消息列表（实验性）"),
            ("reserve", dc_cmd_reserve, "我的预约（实验性）"),
    ):
        p = sub.add_parser(name, help=help_text)
        if name == "collection":
            p.add_argument("action", nargs="?", default="list", choices=["list", "view"])
            p.add_argument("mix_id", nargs="?", help="view 模式的合集 id")
        p.add_argument("--pages", type=int, default=3, help="最多翻页数")
        p.add_argument("-c", "--config", default="config.json", help="配置文件路径")
        p.set_defaults(fn=fn)

    args = parser.parse_args(argv)
    cfg = load_config(args.config)
    logger = setup_logger(cfg.get("log_file"))
    if getattr(args, "no_headless", False):
        cfg["headless"] = False
    args.fn(args, cfg, logger)

DC_SUBCOMMAND_NAMES = ("download", "view", "user", "follow", "history",
                       "watchlater", "favorite", "collection", "message", "reserve")

if __name__ == "__main__":
    # 保留原有全部 CLI 语义：无参 / 管道 / -h / --login / --dry-run / --merge-photos
    
        main()
