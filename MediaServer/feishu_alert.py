#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""飞书报警：上传视频/截图并发送到指定会话。

用法:
    feishu_alert.py --to chat_id --text "文字" [--video a.mp4] [--image b.jpg]

凭据来源（优先级，均为本地配置，不写入仓库）:
    1) 环境变量 FEISHU_APP_ID / FEISHU_APP_SECRET（以及 FEISHU_CHAT_ID）
    2) --config 指定或脚本同目录的 feishu_config.json：
       {"app_id": "...", "app_secret": "...", "chat_id": "..."}
       参考 feishu_config.example.json；该文件已在 .gitignore 中忽略。
"""
import argparse
import json
import os
import pathlib
import sys
import urllib.error
import urllib.request
import uuid

DOMAIN = os.environ.get("FEISHU_DOMAIN", "https://open.feishu.cn").rstrip("/")


CONFIG = {}


def load_config(path=None):
    """读取本地 feishu_config.json（app_id / app_secret / chat_id）。"""
    if not path:
        path = pathlib.Path(__file__).with_name("feishu_config.json")
    cfg_path = pathlib.Path(path)
    if not cfg_path.exists():
        return
    try:
        data = json.loads(cfg_path.read_text(encoding="utf-8"))
    except Exception:
        return
    if isinstance(data, dict):
        for k in ("app_id", "app_secret", "chat_id"):
            if data.get(k):
                CONFIG[k] = str(data[k])


def credential(name):
    """环境变量优先，其次配置文件。"""
    return os.environ.get(name, "") or CONFIG.get(name.replace("FEISHU_", "").lower(), "")


def post_json(url, payload, token=None):
    data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(url, data=data, method="POST")
    req.add_header("Content-Type", "application/json; charset=utf-8")
    if token:
        req.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            return json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        try:
            return json.loads(e.read().decode("utf-8", "replace"))
        except Exception:  # noqa: BLE001
            return {"code": -1, "msg": "HTTP %s" % e.code}


def post_multipart(url, fields, file_field, file_path, token):
    """fields: [(name, value)]; 单文件上传"""
    boundary = "----hermes" + uuid.uuid4().hex
    body = bytearray()
    for name, value in fields:
        body += ("--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n"
                 % (boundary, name, value)).encode("utf-8")
    fname = os.path.basename(file_path)
    body += ("--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
             "Content-Type: application/octet-stream\r\n\r\n" % (boundary, file_field, fname)).encode("utf-8")
    body += pathlib.Path(file_path).read_bytes()
    body += ("\r\n--%s--\r\n" % boundary).encode("utf-8")

    req = urllib.request.Request(url, data=bytes(body), method="POST")
    req.add_header("Content-Type", "multipart/form-data; boundary=" + boundary)
    req.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(req, timeout=180) as r:
            return json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        return {"code": -1, "msg": "HTTP %s: %s" % (e.code, e.read().decode("utf-8", "replace")[:500])}


def get_token():
    app_id = credential("FEISHU_APP_ID")
    app_secret = credential("FEISHU_APP_SECRET")
    if not app_id or not app_secret:
        return None, "missing FEISHU_APP_ID / FEISHU_APP_SECRET (env or feishu_config.json)"
    r = post_json(DOMAIN + "/open-apis/auth/v3/tenant_access_token/internal",
                  {"app_id": app_id, "app_secret": app_secret})
    if r.get("code") != 0:
        return None, "token error: %s" % r
    return r["tenant_access_token"], None


def upload_image(token, path):
    return post_multipart(DOMAIN + "/open-apis/im/v1/images",
                          [("image_type", "message")], "image", path, token)


def upload_file(token, path, file_type="mp4"):
    return post_multipart(DOMAIN + "/open-apis/im/v1/files",
                          [("file_type", file_type), ("file_name", os.path.basename(path))],
                          "file", path, token)


def send_message(token, chat_id, msg_type, content):
    url = DOMAIN + "/open-apis/im/v1/messages?receive_id_type=chat_id"
    return post_json(url, {"receive_id": chat_id, "msg_type": msg_type,
                           "content": json.dumps(content, ensure_ascii=False)}, token)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--to", default="", help="chat_id / open_id / user_id（默认取 feishu_config.json 的 chat_id）")
    ap.add_argument("--config", default="", help="配置文件路径（默认脚本同目录 feishu_config.json）")
    ap.add_argument("--to-type", default="chat_id")
    ap.add_argument("--text", default="")
    ap.add_argument("--video")
    ap.add_argument("--image")
    ap.add_argument("--duration", type=int, default=0, help="视频秒数（media 消息用，可省略）")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--request", help="从 JSON 文件读参数（含 to/text/video/image），避免命令行转义问题")
    ap.add_argument("--result", help="把结果 JSON 写到这里（没有 --request 时也可用）")
    args = ap.parse_args()

    if args.request:
        reqp = pathlib.Path(args.request)
        req = json.loads(reqp.read_text(encoding="utf-8"))
        args.to = req.get("to", args.to)
        args.to_type = req.get("to_type", args.to_type)
        args.text = req.get("text", "")
        args.video = req.get("video") or None
        args.image = req.get("image") or None
        args.duration = int(req.get("duration") or 0)
        args.result = req.get("result") or args.result
        args.dry_run = bool(req.get("dry_run", False))

    load_config(args.config or None)
    if not args.to:
        args.to = CONFIG.get("chat_id", "")
    if not args.to:
        print(json.dumps({"ok": False, "error": "missing --to (or \"to\" in --request file / chat_id in feishu_config.json)"}, ensure_ascii=False))
        return 2

    token, err = get_token()
    if token is None:
        print(json.dumps({"ok": False, "stage": "token", "error": err}, ensure_ascii=False))
        return 2

    result = {"ok": True, "steps": []}
    if args.dry_run:
        print(json.dumps({"ok": True, "token_ok": True}, ensure_ascii=False))
        return 0

    image_key = ""
    if args.image:
        r = upload_image(token, args.image)
        result["steps"].append({"upload_image": r.get("code")})
        if r.get("code") == 0:
            image_key = r["data"]["image_key"]
            # 视频走 media 消息时封面已经用掉了；没有视频才单独发一张图
            if not args.video:
                s = send_message(token, args.to, "image", {"image_key": image_key})
                result["steps"].append({"send_image": s.get("code")})

    if args.video:
        # 飞书规则：file_type=mp4 上传的视频只能用 media 消息发送（且必须带封面），
        # 想要 file 消息就得用 file_type=stream 上传。优先 media（手机可直接播放）。
        r = upload_file(token, args.video, "mp4")
        result["steps"].append({"upload_file_mp4": r.get("code")})
        if r.get("code") == 0:
            fk = r["data"]["file_key"]
            if image_key:
                content = {"file_key": fk, "image_key": image_key}
                if args.duration and args.duration > 0:
                    content["duration"] = int(args.duration)
                s = send_message(token, args.to, "media", content)
                result["steps"].append({"send_media": s.get("code"), "msg": s.get("msg")})
                if s.get("code") != 0:
                    result["ok"] = False
            else:
                # 没有封面 → 退回普通文件消息
                r2 = upload_file(token, args.video, "stream")
                result["steps"].append({"upload_file_stream": r2.get("code")})
                if r2.get("code") == 0:
                    s = send_message(token, args.to, "file", {"file_key": r2["data"]["file_key"]})
                    result["steps"].append({"send_file": s.get("code"), "msg": s.get("msg")})
                    if s.get("code") != 0:
                        result["ok"] = False
                else:
                    result["ok"] = False
        else:
            result["ok"] = False

    if args.text:
        s = send_message(token, args.to, "text", {"text": args.text})
        result["steps"].append({"send_text": s.get("code"), "msg": s.get("msg")})
        if s.get("code") != 0:
            result["ok"] = False

    out = json.dumps(result, ensure_ascii=False)
    if args.result:
        try:
            pathlib.Path(args.result).write_text(out, encoding="utf-8")
        except Exception as e:  # noqa: BLE001
            result["result_write_error"] = str(e)
            out = json.dumps(result, ensure_ascii=False)
    print(out)
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
