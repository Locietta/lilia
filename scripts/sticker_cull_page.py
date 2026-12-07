"""Build an offline page for picking registered stickers to remove from the pool.

    uv run --with pillow scripts/sticker_cull_page.py --data-dir ~/.local/share/lilia --out stickers-cull

Writes <out>/index.html and <out>/img/ (small WebP thumbnails, animated ones
stay animated). Clicking a sticker marks it for removal under the current
reason; marks persist in the browser and export as cull.json, for
scripts/apply_sticker_cull.py. The page holds the stickers themselves: keep it
out of the tree (ops/ is ignored).
"""

import argparse
import contextlib
import json
import os
import sqlite3
from pathlib import Path

from PIL import Image, ImageSequence

THUMB = 112
MAX_FRAMES = 24

REASONS = ["黄豆脸", "意义不明", "画风不喜欢", "其他"]


def flatten(frame):
    copy = frame.convert("RGBA")
    copy.thumbnail((THUMB, THUMB))
    flat = Image.new("RGB", copy.size, "white")
    flat.paste(copy, mask=copy.getchannel("A"))
    return flat


def thumbnail(source, target):
    with Image.open(source) as image:
        if getattr(image, "is_animated", False) and image.n_frames > 1:
            # Copy each frame as the iterator comes to it; long animations keep
            # every step-th frame at the same pace.
            step = -(-image.n_frames // MAX_FRAMES)
            frames, durations = [], []
            for index, frame in enumerate(ImageSequence.Iterator(image)):
                duration = frame.info.get("duration") or 100
                if index % step:
                    durations[-1] += duration
                    continue
                frames.append(flatten(frame))
                durations.append(duration)
            frames[0].save(
                target,
                "WEBP",
                save_all=True,
                append_images=frames[1:],
                duration=durations,
                loop=0,
                quality=70,
            )
            return
        flatten(image).save(target, "WEBP", quality=75)


PAGE = """<!doctype html>
<html lang="zh"><head><meta charset="utf-8"><title>lilia 表情清理</title>
<style>
body { font-family: system-ui, sans-serif; margin: 0; }
#bar { position: sticky; top: 0; background: #fff; padding: 8px; border-bottom: 1px solid #ddd; z-index: 1; display: flex; flex-wrap: wrap; gap: 10px; align-items: center; font-size: 14px; }
#bar .r { padding: 3px 8px; border: 1px solid #ccc; border-radius: 4px; background: #fafafa; cursor: pointer; }
#bar .r.active { background: #c33; color: #fff; border-color: #c33; }
#grid { display: flex; flex-wrap: wrap; gap: 4px; padding: 8px; }
.s { width: 120px; border: 3px solid transparent; border-radius: 6px; cursor: pointer; text-align: center; font-size: 11px; position: relative; }
.s img { width: 112px; height: 112px; object-fit: contain; background: #f4f4f4; display: block; margin: 0 auto; }
.s .t { white-space: nowrap; overflow: hidden; text-overflow: ellipsis; color: #555; }
.s.del { border-color: #c33; background: #fbe4e4; }
.s.del img { opacity: .35; }
.s .why { display: none; position: absolute; top: 40px; left: 0; right: 0; color: #c33; font-weight: bold; font-size: 13px; }
.s.del .why { display: block; }
</style></head><body>
<div id="bar">
  <span>删除理由（数字键切换）：<span id="reasons"></span></span>
  <input id="filter" placeholder="筛选标签/描述" size="14">
  <select id="show"><option value="all">全部</option><option value="del">只看标删</option><option value="keep">只看未标</option></select>
  <select id="sort"><option value="id">按入库顺序</option><option value="seen">按出现次数</option><option value="used">按她用过的次数</option><option value="gif">动图在前</option></select>
  <b id="count"></b>
  <button id="export">导出 cull.json</button>
  <label>导入 <input type="file" id="import" accept=".json"></label>
</div>
<div id="grid"></div>
<script>
const STICKERS = __STICKERS__;
const REASONS = __REASONS__;
const KEY = "lilia-sticker-cull-v1";
let state = JSON.parse(localStorage.getItem(KEY) || "null") || {delete: {}};
let reason = REASONS[0], last = null, shown = [];
const save = () => localStorage.setItem(KEY, JSON.stringify(state));
function renderReasons() {
  const box = document.getElementById("reasons"); box.innerHTML = "";
  REASONS.forEach((r, i) => {
    const b = document.createElement("span"); b.className = "r" + (r === reason ? " active" : "");
    b.textContent = `${i + 1} ${r}`; b.onclick = () => { reason = r; renderReasons(); }; box.appendChild(b);
  });
}
function count() {
  const n = Object.keys(state.delete).length;
  const by = {}; for (const r of Object.values(state.delete)) by[r] = (by[r] || 0) + 1;
  document.getElementById("count").textContent = `共 ${STICKERS.length} 张，标删 ${n} 张` + (n ? "（" + Object.entries(by).map(([r, k]) => `${r} ${k}`).join("，") + "）" : "");
}
function paint(d, s) {
  const r = state.delete[s.id];
  d.classList.toggle("del", !!r); d.querySelector(".why").textContent = r || "";
}
function toggle(s, mark) {
  if (mark) state.delete[s.id] = reason; else delete state.delete[s.id];
}
function render() {
  const filter = document.getElementById("filter").value.trim();
  const show = document.getElementById("show").value, sort = document.getElementById("sort").value;
  shown = STICKERS.filter(s => {
    if (filter && !(s.tags + s.description).includes(filter)) return false;
    if (show === "del" && !state.delete[s.id]) return false;
    if (show === "keep" && state.delete[s.id]) return false;
    return true;
  });
  if (sort === "seen") shown.sort((a, b) => b.seen - a.seen);
  else if (sort === "used") shown.sort((a, b) => b.used - a.used);
  else if (sort === "gif") shown.sort((a, b) => b.gif - a.gif || a.id - b.id);
  const grid = document.getElementById("grid"); grid.innerHTML = "";
  shown.forEach((s, index) => {
    const d = document.createElement("div"); d.className = "s";
    d.title = `s${s.id}  出现 ${s.seen} 次，她用过 ${s.used} 次\\n[${s.tags}]\\n${s.description}`;
    const img = document.createElement("img"); img.loading = "lazy"; img.src = `img/${s.id}.webp`;
    const label = document.createElement("div"); label.className = "t"; label.textContent = `s${s.id} ${s.tags}`;
    const why = document.createElement("div"); why.className = "why";
    d.append(img, label, why);
    paint(d, s);
    d.onclick = e => {
      // Shift-click marks (or clears) everything from the last click to here.
      const mark = e.shiftKey && last !== null ? !!state.delete[shown[last].id] : !state.delete[s.id];
      if (e.shiftKey && last !== null) {
        const [a, b] = [Math.min(last, index), Math.max(last, index)];
        for (let i = a; i <= b; ++i) { toggle(shown[i], mark); paint(grid.children[i], shown[i]); }
      } else { toggle(s, mark); paint(d, s); }
      last = index; save(); count();
    };
    grid.appendChild(d);
  });
  last = null; count();
}
document.addEventListener("keydown", e => {
  if (e.target.tagName === "INPUT") return;
  const i = Number(e.key) - 1;
  if (i >= 0 && i < REASONS.length) { reason = REASONS[i]; renderReasons(); }
});
document.getElementById("filter").oninput = render;
document.getElementById("show").onchange = render;
document.getElementById("sort").onchange = render;
document.getElementById("export").onclick = () => {
  const blob = new Blob([JSON.stringify(state, null, 1)], {type: "application/json"});
  const a = document.createElement("a"); a.href = URL.createObjectURL(blob); a.download = "cull.json"; a.click();
};
document.getElementById("import").onchange = async e => {
  const file = e.target.files[0]; if (!file) return;
  state = JSON.parse(await file.text()); state.delete = state.delete || {}; save(); render();
};
renderReasons(); render();
</script></body></html>
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--data-dir", default="~/.local/share/lilia")
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    data = os.path.expanduser(args.data_dir)
    images = os.path.join(args.out, "img")
    os.makedirs(images, mode=0o700, exist_ok=True)
    if os.name == "posix":
        os.chmod(args.out, 0o700)
    db_path = Path(data, "lilia.db").resolve()
    stickers, failed = [], 0
    with contextlib.closing(
        sqlite3.connect(f"{db_path.as_uri()}?mode=ro", uri=True)
    ) as db:
        for sticker_id, path, media_type, tags, description, seen, used in db.execute(
            "SELECT id, path, media_type, tags, description, seen, used FROM stickers WHERE status = 'registered' ORDER BY id"
        ):
            target = os.path.join(images, f"{sticker_id}.webp")
            try:
                if not os.path.exists(target):
                    thumbnail(os.path.join(data, path), target)
            except (OSError, ValueError):
                failed += 1
                continue
            stickers.append(
                {
                    "id": sticker_id,
                    "tags": tags,
                    "description": description,
                    "seen": seen,
                    "used": used,
                    "gif": media_type == "image/gif",
                }
            )
    page = PAGE.replace(
        "__STICKERS__", json.dumps(stickers, ensure_ascii=False).replace("</", "<\\/")
    ).replace(
        "__REASONS__", json.dumps(REASONS, ensure_ascii=False).replace("</", "<\\/")
    )
    index_path = os.path.join(args.out, "index.html")
    if os.name == "posix":
        fd = os.open(index_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as out:
            out.write(page)
        os.chmod(index_path, 0o600)
    else:
        with open(index_path, "w", encoding="utf-8") as out:
            out.write(page)
    print(f"{len(stickers)} stickers ({failed} unreadable) -> {args.out}")


if __name__ == "__main__":
    main()
