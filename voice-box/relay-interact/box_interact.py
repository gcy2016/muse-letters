#!/usr/bin/env python3
"""Interactive backend for Lulu Voice Box (UI-05: Messages, Miss-You, Daily Quotes).

Mounted onto canlink-relay's aiohttp app without modifying any existing CANLink
routes or behavior. Persists data in SQLite and serves a mobile-first private
portal for sending text/voice/scheduled messages and managing daily quotes.
"""
from __future__ import annotations

import asyncio
import json
import logging
import os
import re
import secrets
import shutil
import sqlite3
import subprocess
import tempfile
import time
import urllib.request
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any

from aiohttp import web

LOG = logging.getLogger("box-interact")
CST = timezone(timedelta(hours=8))
DEFAULT_BOX = "box-44bd8d70e744"

_MEDIA_NAME_RE = re.compile(r"^[0-9a-f]{32}\.mp3$")
_DATE_YMD_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")
_DATE_MD_RE = re.compile(r"^\d{2}-\d{2}$")


def cst_now() -> datetime:
    return datetime.now(CST)


def cst_today_ymd() -> str:
    return cst_now().strftime("%Y-%m-%d")


class DingTalkNotifier:
    """Sends 1-on-1 private DingTalk robot messages (oToMessages/batchSend)."""

    def __init__(self, cfg: dict[str, Any] | None) -> None:
        cfg = cfg or {}
        self.client_id = str(cfg.get("client_id", "")).strip()
        self.client_secret = str(cfg.get("client_secret", "")).strip()
        self.robot_code = str(cfg.get("robot_code", "")).strip() or self.client_id
        self.staff_id = str(cfg.get("staff_id", "")).strip()
        self._tok = ""
        self._tok_exp = 0.0

    @property
    def configured(self) -> bool:
        return bool(self.client_id and self.client_secret and self.robot_code and self.staff_id)

    def _http_json(self, url: str, payload: dict[str, Any], headers: dict[str, str]) -> dict[str, Any]:
        req = urllib.request.Request(
            url,
            data=json.dumps(payload, ensure_ascii=False).encode("utf-8"),
            headers=headers,
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=8) as r:
            return json.loads(r.read().decode("utf-8"))

    def _access_token(self) -> str:
        now = time.time()
        if self._tok and now < self._tok_exp:
            return self._tok
        r = self._http_json(
            "https://api.dingtalk.com/v1.0/oauth2/accessToken",
            {"appKey": self.client_id, "appSecret": self.client_secret},
            {"Content-Type": "application/json"},
        )
        tok = r.get("accessToken")
        if not tok:
            raise RuntimeError(f"dingtalk accessToken failed: {r}")
        self._tok = tok
        self._tok_exp = now + int(r.get("expireIn", 7200)) - 300
        return tok

    def send_text_sync(self, content: str) -> tuple[bool, str]:
        if not self.configured:
            return False, "dingtalk_not_configured"
        try:
            tok = self._access_token()
            r = self._http_json(
                "https://api.dingtalk.com/v1.0/robot/oToMessages/batchSend",
                {
                    "robotCode": self.robot_code,
                    "userIds": [self.staff_id],
                    "msgKey": "sampleText",
                    "msgParam": json.dumps({"content": content}, ensure_ascii=False),
                },
                {
                    "Content-Type": "application/json",
                    "x-acs-dingtalk-access-token": tok,
                },
            )
            qkey = r.get("processQueryKey")
            if not qkey:
                return False, f"no_query_key:{str(r)[:120]}"
            return True, str(qkey)
        except Exception as e:
            LOG.warning("dingtalk send failed: %r", e)
            return False, str(e)[:180]


class BoxInteract:
    def __init__(self, relay: Any, cfg: dict[str, Any]) -> None:
        self.relay = relay
        self.cfg = cfg
        icfg = cfg.get("interact", {})
        self.default_box = str(icfg.get("default_box", DEFAULT_BOX))
        self.portal_token = str(icfg.get("portal_token", "")).strip()
        self.public_base = str(icfg.get("public_base_url", "")).rstrip("/")
        if not self.public_base and cfg.get("latest_url"):
            m = re.match(r"^(https?://[^/]+)", str(cfg["latest_url"]))
            if m:
                self.public_base = m.group(1)

        base_dir = Path(cfg.get("state_file", "/home/ds/canlink-relay/state.json")).resolve().parent
        self.db_path = Path(icfg.get("db_path", str(base_dir / "data" / "box_interact.db")))
        self.media_dir = Path(icfg.get("media_dir", str(base_dir / "media")))
        self.portal_html_path = Path(
            icfg.get("portal_html", str(Path(__file__).resolve().parent / "portal.html"))
        )
        self.db_path.parent.mkdir(parents=True, exist_ok=True)
        self.media_dir.mkdir(parents=True, exist_ok=True)

        self.notifier = DingTalkNotifier(icfg.get("dingtalk"))
        self._init_db()
        self._sched_task: asyncio.Task[Any] | None = None

    def _conn(self) -> sqlite3.Connection:
        c = sqlite3.connect(str(self.db_path), timeout=10)
        c.row_factory = sqlite3.Row
        return c

    def _init_db(self) -> None:
        with self._conn() as db:
            db.execute("PRAGMA journal_mode=WAL;")
            db.executescript(
                """
                CREATE TABLE IF NOT EXISTS messages (
                    id TEXT PRIMARY KEY,
                    box TEXT NOT NULL,
                    sender TEXT NOT NULL DEFAULT '噜噜小兵',
                    msg_type TEXT NOT NULL DEFAULT 'text',
                    text TEXT NOT NULL DEFAULT '',
                    voice_url TEXT NOT NULL DEFAULT '',
                    voice_dur_sec INTEGER NOT NULL DEFAULT 0,
                    created_at INTEGER NOT NULL,
                    deliver_at INTEGER NOT NULL,
                    delivered INTEGER NOT NULL DEFAULT 0,
                    delivered_at INTEGER NOT NULL DEFAULT 0,
                    read_at INTEGER NOT NULL DEFAULT 0
                );
                CREATE INDEX IF NOT EXISTS idx_messages_box_due
                    ON messages(box, delivered, deliver_at);

                CREATE TABLE IF NOT EXISTS daily_quotes (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    box TEXT NOT NULL,
                    date_ymd TEXT NOT NULL DEFAULT '',
                    short_text TEXT NOT NULL DEFAULT '',
                    long_text TEXT NOT NULL DEFAULT '',
                    special_tag TEXT NOT NULL DEFAULT '',
                    special_title TEXT NOT NULL DEFAULT '',
                    voice_url TEXT NOT NULL DEFAULT '',
                    created_at INTEGER NOT NULL
                );
                CREATE INDEX IF NOT EXISTS idx_daily_box_date
                    ON daily_quotes(box, date_ymd);

                CREATE TABLE IF NOT EXISTS box_profile (
                    box TEXT PRIMARY KEY,
                    love_start_date TEXT NOT NULL DEFAULT '',
                    updated_at INTEGER NOT NULL DEFAULT 0
                );

                CREATE TABLE IF NOT EXISTS miss_you_log (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    box TEXT NOT NULL,
                    req_id TEXT NOT NULL DEFAULT '',
                    created_at INTEGER NOT NULL,
                    notify_ok INTEGER NOT NULL DEFAULT 0,
                    notify_detail TEXT NOT NULL DEFAULT ''
                );
                """
            )

    # ------------------------------------------------------------------ auth
    def portal_ok(self, request: web.Request) -> bool:
        if self.relay.admin_ok(request):
            return True
        if not self.portal_token:
            return False
        auth = request.headers.get("Authorization", "")
        tok = auth[7:].strip() if auth.startswith("Bearer ") else ""
        if not tok:
            tok = request.query.get("token", "").strip()
        return bool(tok) and secrets.compare_digest(tok, self.portal_token)

    def _require_portal(self, request: web.Request) -> None:
        if not self.portal_ok(request):
            raise web.HTTPUnauthorized(text="portal token required\n")

    def _box_name(self, request: web.Request, body: dict[str, Any] | None = None) -> str:
        box = ""
        if body and body.get("box"):
            box = str(body["box"]).strip()
        elif request.query.get("box"):
            box = request.query["box"].strip()
        return box or self.default_box

    # ------------------------------------------------------------ box events
    async def on_box_online(self, box: str) -> None:
        await self.deliver_pending(box)

    async def deliver_pending(self, box: str) -> int:
        rec = self.relay.boxes.get(box)
        if not rec or not rec.get("connected"):
            return 0
        now = int(time.time())
        with self._conn() as db:
            rows = db.execute(
                """
                SELECT id, sender, msg_type, text, voice_url, voice_dur_sec, created_at, deliver_at
                FROM messages
                WHERE box = ? AND delivered = 0 AND deliver_at <= ?
                ORDER BY deliver_at ASC, created_at ASC
                LIMIT 20
                """,
                (box, now),
            ).fetchall()
        sent = 0
        for row in rows:
            payload = {
                "type": "msg",
                "id": row["id"],
                "sender": row["sender"],
                "msg_type": row["msg_type"],
                "text": row["text"],
                "voice_url": row["voice_url"],
                "voice_dur_sec": int(row["voice_dur_sec"] or 0),
                "ts_epoch": int(row["deliver_at"] or row["created_at"]),
            }
            ok = await self.relay.send_box(box, json.dumps(payload, ensure_ascii=False))
            if not ok:
                break
            with self._conn() as db:
                db.execute(
                    "UPDATE messages SET delivered = 1, delivered_at = ? WHERE id = ?",
                    (int(time.time()), row["id"]),
                )
            sent += 1
            LOG.info("box %s delivered msg id=%s type=%s", box, row["id"], row["msg_type"])
            await asyncio.sleep(0.12)
        return sent

    async def on_box_msg_ack(self, box: str, obj: dict[str, Any]) -> None:
        msg_id = str(obj.get("id", "")).strip()
        if not msg_id:
            return
        with self._conn() as db:
            db.execute(
                "UPDATE messages SET delivered = 1, delivered_at = CASE WHEN delivered_at=0 THEN ? ELSE delivered_at END WHERE id = ? AND box = ?",
                (int(time.time()), msg_id, box),
            )

    async def on_box_msg_read(self, box: str, obj: dict[str, Any]) -> None:
        msg_id = str(obj.get("id", "")).strip()
        if not msg_id:
            return
        now = int(time.time())
        with self._conn() as db:
            db.execute(
                "UPDATE messages SET delivered = 1, read_at = CASE WHEN read_at=0 THEN ? ELSE read_at END WHERE id = ? AND box = ?",
                (now, msg_id, box),
            )
        LOG.info("box %s marked msg read id=%s", box, msg_id)

    async def on_box_miss_you(self, box: str, obj: dict[str, Any]) -> None:
        req_id = str(obj.get("id", "")).strip() or f"my-{int(time.time())}"
        now_dt = cst_now()
        msg_text = f"♥ 噜噜大王在语音盒子上点了「想你了」！({now_dt.strftime('%m-%d %H:%M')})"
        ok, detail = await asyncio.to_thread(self.notifier.send_text_sync, msg_text)
        with self._conn() as db:
            db.execute(
                "INSERT INTO miss_you_log(box, req_id, created_at, notify_ok, notify_detail) VALUES(?,?,?,?,?)",
                (box, req_id, int(time.time()), 1 if ok else 0, detail),
            )
        LOG.info("box %s miss_you id=%s notify_ok=%s detail=%s", box, req_id, ok, detail)
        ack = {
            "type": "miss_you_ack",
            "id": req_id,
            "ok": bool(ok),
            "error": "" if ok else detail,
        }
        await self.relay.send_box(box, json.dumps(ack, ensure_ascii=False))
        await self.relay.broadcast_ops(
            {"event": "miss_you", "box": box, "id": req_id, "ok": bool(ok), "detail": detail}
        )

    async def scheduler_loop(self) -> None:
        while True:
            try:
                now = int(time.time())
                with self._conn() as db:
                    boxes = [
                        r["box"]
                        for r in db.execute(
                            "SELECT DISTINCT box FROM messages WHERE delivered = 0 AND deliver_at <= ?",
                            (now,),
                        ).fetchall()
                    ]
                for box in boxes:
                    await self.deliver_pending(box)
            except asyncio.CancelledError:
                raise
            except Exception as e:
                LOG.warning("scheduler tick error: %r", e)
            await asyncio.sleep(10)

    def start_background(self, app: web.Application) -> None:
        async def _on_startup(_: web.Application) -> None:
            self._sched_task = asyncio.create_task(self.scheduler_loop())

        async def _on_cleanup(_: web.Application) -> None:
            if self._sched_task:
                self._sched_task.cancel()
                try:
                    await self._sched_task
                except asyncio.CancelledError:
                    pass

        app.on_startup.append(_on_startup)
        app.on_cleanup.append(_on_cleanup)

    # ----------------------------------------------------------- daily logic
    def resolve_daily(self, box: str, today_ymd: str | None = None) -> dict[str, Any]:
        today = today_ymd or cst_today_ymd()
        mmdd = today[5:10]
        with self._conn() as db:
            prof = db.execute(
                "SELECT love_start_date FROM box_profile WHERE box = ?", (box,)
            ).fetchone()
            love_start = prof["love_start_date"] if prof else ""

            # 1. Exact date match (YYYY-MM-DD) has highest priority
            row = db.execute(
                "SELECT * FROM daily_quotes WHERE box = ? AND date_ymd = ? ORDER BY id DESC LIMIT 1",
                (box, today),
            ).fetchone()
            # 2. Annual recurring match (MM-DD)
            if row is None:
                row = db.execute(
                    "SELECT * FROM daily_quotes WHERE box = ? AND date_ymd = ? ORDER BY id DESC LIMIT 1",
                    (box, mmdd),
                ).fetchone()
            # 3. General rotating pool (date_ymd = '')
            if row is None:
                pool = db.execute(
                    "SELECT * FROM daily_quotes WHERE box = ? AND date_ymd = '' ORDER BY id ASC",
                    (box,),
                ).fetchall()
                if pool:
                    d_ord = datetime.strptime(today, "%Y-%m-%d").toordinal()
                    row = pool[d_ord % len(pool)]

        if row is None:
            return {
                "date_ymd": today,
                "short_text": "今天也要开开心心呀～",
                "long_text": "今天也要开开心心呀～记得按时吃饭，想你啦。",
                "special_tag": "",
                "special_title": "",
                "voice_url": "",
                "love_start_date": love_start,
            }
        return {
            "date_ymd": today,
            "short_text": row["short_text"],
            "long_text": row["long_text"] or row["short_text"],
            "special_tag": row["special_tag"],
            "special_title": row["special_title"],
            "voice_url": row["voice_url"],
            "love_start_date": love_start,
        }

    # ---------------------------------------------------------- HTTP routes
    def register_routes(self, app: web.Application) -> None:
        async def box_daily(request: web.Request) -> web.Response:
            box = self.relay.box_for_token(request)
            if box is None:
                raise web.HTTPUnauthorized(text="box token required\n")
            return web.json_response(self.resolve_daily(box))

        async def box_media(request: web.Request) -> web.StreamResponse:
            name = request.match_info["name"]
            if not _MEDIA_NAME_RE.fullmatch(name):
                raise web.HTTPBadRequest(text="bad media name\n")
            path = (self.media_dir / name).resolve()
            if path.parent != self.media_dir.resolve() or not path.is_file():
                raise web.HTTPNotFound(text="not found\n")
            return web.FileResponse(
                path,
                headers={
                    "Content-Type": "audio/mpeg",
                    "Cache-Control": "public, max-age=604800",
                },
            )

        async def portal_page(_: web.Request) -> web.Response:
            if not self.portal_html_path.is_file():
                raise web.HTTPNotFound(text="portal not installed\n")
            return web.Response(
                text=self.portal_html_path.read_text(encoding="utf-8"),
                content_type="text/html",
                charset="utf-8",
                headers={"Cache-Control": "no-store"},
            )

        async def admin_overview(request: web.Request) -> web.Response:
            self._require_portal(request)
            box = self._box_name(request)
            rec = self.relay.boxes.get(box, {})
            pub = self.relay.public_record(rec) if rec else {"box": box, "connected": False}
            with self._conn() as db:
                prof = db.execute(
                    "SELECT love_start_date FROM box_profile WHERE box = ?", (box,)
                ).fetchone()
                miss_rows = db.execute(
                    "SELECT id, req_id, created_at, notify_ok, notify_detail FROM miss_you_log WHERE box = ? ORDER BY id DESC LIMIT 20",
                    (box,),
                ).fetchall()
                counts = db.execute(
                    """
                    SELECT COUNT(*) AS total,
                           SUM(CASE WHEN delivered=0 THEN 1 ELSE 0 END) AS pending,
                           SUM(CASE WHEN delivered=1 AND read_at=0 THEN 1 ELSE 0 END) AS unread
                    FROM messages WHERE box = ?
                    """,
                    (box,),
                ).fetchone()
            return web.json_response(
                {
                    "ok": True,
                    "box": box,
                    "server_time": int(time.time()),
                    "status": pub,
                    "dingtalk_configured": self.notifier.configured,
                    "love_start_date": prof["love_start_date"] if prof else "",
                    "daily_today": self.resolve_daily(box),
                    "msg_counts": {
                        "total": int(counts["total"] or 0),
                        "pending": int(counts["pending"] or 0),
                        "unread": int(counts["unread"] or 0),
                    },
                    "miss_you_log": [dict(r) for r in miss_rows],
                }
            )

        async def admin_list_messages(request: web.Request) -> web.Response:
            self._require_portal(request)
            box = self._box_name(request)
            with self._conn() as db:
                rows = db.execute(
                    """
                    SELECT id, box, sender, msg_type, text, voice_url, voice_dur_sec,
                           created_at, deliver_at, delivered, delivered_at, read_at
                    FROM messages WHERE box = ?
                    ORDER BY created_at DESC LIMIT 50
                    """,
                    (box,),
                ).fetchall()
            return web.json_response({"ok": True, "messages": [dict(r) for r in rows]})

        async def admin_create_message(request: web.Request) -> web.Response:
            self._require_portal(request)
            data = await request.json()
            box = self._box_name(request, data)
            sender = str(data.get("sender", "噜噜小兵")).strip()[:30] or "噜噜小兵"
            text = str(data.get("text", "")).strip()[:360]
            voice_url = str(data.get("voice_url", "")).strip()[:240]
            voice_dur_sec = max(0, int(data.get("voice_dur_sec") or 0))
            msg_type = "voice" if voice_url else "text"
            if not text and not voice_url:
                raise web.HTTPBadRequest(text="text or voice_url required\n")

            now = int(time.time())
            deliver_at = now
            sched = str(data.get("deliver_at_iso", "")).strip()
            if sched:
                try:
                    dt = datetime.fromisoformat(sched)
                    if dt.tzinfo is None:
                        dt = dt.replace(tzinfo=CST)
                    deliver_at = max(now, int(dt.timestamp()))
                except Exception:
                    raise web.HTTPBadRequest(text="bad deliver_at_iso\n")

            msg_id = f"m-{now}-{secrets.token_hex(3)}"
            with self._conn() as db:
                db.execute(
                    """
                    INSERT INTO messages(id, box, sender, msg_type, text, voice_url, voice_dur_sec, created_at, deliver_at)
                    VALUES(?,?,?,?,?,?,?,?,?)
                    """,
                    (msg_id, box, sender, msg_type, text, voice_url, voice_dur_sec, now, deliver_at),
                )
            delivered_now = 0
            if deliver_at <= now:
                delivered_now = await self.deliver_pending(box)
            return web.json_response(
                {
                    "ok": True,
                    "id": msg_id,
                    "delivered_now": bool(delivered_now),
                    "scheduled": deliver_at > now,
                }
            )

        async def admin_delete_message(request: web.Request) -> web.Response:
            self._require_portal(request)
            msg_id = request.match_info["id"]
            with self._conn() as db:
                cur = db.execute("DELETE FROM messages WHERE id = ?", (msg_id,))
            return web.json_response({"ok": True, "deleted": cur.rowcount})

        async def admin_list_daily(request: web.Request) -> web.Response:
            self._require_portal(request)
            box = self._box_name(request)
            with self._conn() as db:
                prof = db.execute(
                    "SELECT love_start_date FROM box_profile WHERE box = ?", (box,)
                ).fetchone()
                rows = db.execute(
                    "SELECT * FROM daily_quotes WHERE box = ? ORDER BY CASE WHEN date_ymd='' THEN 1 ELSE 0 END, date_ymd ASC, id DESC",
                    (box,),
                ).fetchall()
            return web.json_response(
                {
                    "ok": True,
                    "love_start_date": prof["love_start_date"] if prof else "",
                    "today": self.resolve_daily(box),
                    "quotes": [dict(r) for r in rows],
                }
            )

        async def admin_save_profile(request: web.Request) -> web.Response:
            self._require_portal(request)
            data = await request.json()
            box = self._box_name(request, data)
            love_date = str(data.get("love_start_date", "")).strip()
            if love_date and not _DATE_YMD_RE.fullmatch(love_date):
                raise web.HTTPBadRequest(text="love_start_date must be YYYY-MM-DD\n")
            with self._conn() as db:
                db.execute(
                    """
                    INSERT INTO box_profile(box, love_start_date, updated_at)
                    VALUES(?,?,?)
                    ON CONFLICT(box) DO UPDATE SET love_start_date=excluded.love_start_date, updated_at=excluded.updated_at
                    """,
                    (box, love_date, int(time.time())),
                )
            pushed = await self.relay.send_box(box, json.dumps({"type": "daily_refresh"}))
            return web.json_response({"ok": True, "love_start_date": love_date, "pushed": pushed})

        async def admin_save_quote(request: web.Request) -> web.Response:
            self._require_portal(request)
            data = await request.json()
            box = self._box_name(request, data)
            date_ymd = str(data.get("date_ymd", "")).strip()
            if date_ymd and not (_DATE_YMD_RE.fullmatch(date_ymd) or _DATE_MD_RE.fullmatch(date_ymd)):
                raise web.HTTPBadRequest(text="date_ymd must be empty, YYYY-MM-DD, or MM-DD\n")
            short_text = str(data.get("short_text", "")).strip()[:90]
            long_text = str(data.get("long_text", "")).strip()[:480]
            special_tag = str(data.get("special_tag", "")).strip()[:30]
            special_title = str(data.get("special_title", "")).strip()[:44]
            voice_url = str(data.get("voice_url", "")).strip()[:240]
            if not short_text and not long_text:
                raise web.HTTPBadRequest(text="short_text or long_text required\n")
            if not short_text:
                short_text = long_text[:30]
            with self._conn() as db:
                cur = db.execute(
                    """
                    INSERT INTO daily_quotes(box, date_ymd, short_text, long_text, special_tag, special_title, voice_url, created_at)
                    VALUES(?,?,?,?,?,?,?,?)
                    """,
                    (box, date_ymd, short_text, long_text, special_tag, special_title, voice_url, int(time.time())),
                )
                qid = cur.lastrowid
            pushed = await self.relay.send_box(box, json.dumps({"type": "daily_refresh"}))
            return web.json_response({"ok": True, "id": qid, "pushed": pushed})

        async def admin_delete_quote(request: web.Request) -> web.Response:
            self._require_portal(request)
            qid = int(request.match_info["id"])
            box = self._box_name(request)
            with self._conn() as db:
                cur = db.execute("DELETE FROM daily_quotes WHERE id = ?", (qid,))
            await self.relay.send_box(box, json.dumps({"type": "daily_refresh"}))
            return web.json_response({"ok": True, "deleted": cur.rowcount})

        async def admin_refresh_box(request: web.Request) -> web.Response:
            self._require_portal(request)
            box = self._box_name(request)
            pushed = await self.relay.send_box(box, json.dumps({"type": "daily_refresh"}))
            delivered = await self.deliver_pending(box)
            return web.json_response({"ok": True, "pushed_daily": pushed, "delivered_msgs": delivered})

        async def admin_test_dingtalk(request: web.Request) -> web.Response:
            self._require_portal(request)
            now_dt = cst_now()
            ok, detail = await asyncio.to_thread(
                self.notifier.send_text_sync,
                f"♥ 语音盒子「想你了」钉钉通道测试成功！({now_dt.strftime('%m-%d %H:%M:%S')})",
            )
            return web.json_response({"ok": ok, "detail": detail})

        async def admin_upload_audio(request: web.Request) -> web.Response:
            self._require_portal(request)
            reader = await request.multipart()
            raw_bytes = bytearray()
            ext = ".webm"
            while True:
                part = await reader.next()
                if part is None:
                    break
                if part.name == "file":
                    fname = part.filename or "rec.webm"
                    _, fext = os.path.splitext(fname)
                    if fext and len(fext) <= 8:
                        ext = fext.lower()
                    while True:
                        chunk = await part.read_chunk(65536)
                        if not chunk:
                            break
                        raw_bytes.extend(chunk)
                        if len(raw_bytes) > 12 * 1024 * 1024:
                            raise web.HTTPRequestEntityTooLarge(max_size=12 * 1024 * 1024, actual_size=len(raw_bytes))
                    break
            if not raw_bytes:
                raise web.HTTPBadRequest(text="empty audio upload\n")

            ffmpeg = shutil.which("ffmpeg") or "/usr/bin/ffmpeg"
            ffprobe = shutil.which("ffprobe") or "/usr/bin/ffprobe"
            out_name = f"{secrets.token_hex(16)}.mp3"
            out_path = self.media_dir / out_name

            def _convert() -> int:
                with tempfile.NamedTemporaryFile(suffix=ext, delete=False) as tf:
                    tf.write(raw_bytes)
                    in_path = tf.name
                try:
                    p = subprocess.run(
                        [
                            ffmpeg, "-y", "-i", in_path,
                            "-vn", "-ac", "1", "-ar", "24000", "-b:a", "64k",
                            "-f", "mp3", str(out_path),
                        ],
                        capture_output=True, text=True, timeout=45,
                    )
                    if p.returncode != 0:
                        raise RuntimeError(p.stderr[-200:])
                    dur = 0
                    try:
                        pr = subprocess.run(
                            [
                                ffprobe, "-v", "error", "-show_entries", "format=duration",
                                "-of", "default=noprint_wrappers=1:nokey=1", str(out_path),
                            ],
                            capture_output=True, text=True, timeout=10,
                        )
                        if pr.returncode == 0 and pr.stdout.strip():
                            dur = max(1, int(round(float(pr.stdout.strip()))))
                    except Exception:
                        pass
                    return dur
                finally:
                    try:
                        os.unlink(in_path)
                    except OSError:
                        pass

            try:
                dur = await asyncio.to_thread(_convert)
            except Exception as e:
                LOG.warning("audio convert failed: %r", e)
                raise web.HTTPBadRequest(text=f"audio convert failed: {e}\n")

            base = self.public_base
            if not base:
                base = f"https://{request.host}"
            voice_url = f"{base}/api/box/media/{out_name}"
            return web.json_response({"ok": True, "voice_url": voice_url, "voice_dur_sec": dur})

        # Box-facing routes
        app.router.add_get("/api/box/daily", box_daily)
        app.router.add_get("/api/box/media/{name}", box_media)

        # Portal page + Admin API
        app.router.add_get("/box-portal/", portal_page)
        app.router.add_get("/box-portal", portal_page)
        app.router.add_get("/api/box-admin/overview", admin_overview)
        app.router.add_get("/api/box-admin/messages", admin_list_messages)
        app.router.add_post("/api/box-admin/messages", admin_create_message)
        app.router.add_delete("/api/box-admin/messages/{id}", admin_delete_message)
        app.router.add_get("/api/box-admin/daily", admin_list_daily)
        app.router.add_post("/api/box-admin/profile", admin_save_profile)
        app.router.add_post("/api/box-admin/quotes", admin_save_quote)
        app.router.add_delete("/api/box-admin/quotes/{id}", admin_delete_quote)
        app.router.add_post("/api/box-admin/refresh", admin_refresh_box)
        app.router.add_post("/api/box-admin/test-dingtalk", admin_test_dingtalk)
        app.router.add_post("/api/box-admin/upload-audio", admin_upload_audio)
