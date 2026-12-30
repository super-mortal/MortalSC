#include "mortalsc/html_motion_templates.h"

#include <array>
#include <string>

namespace mortalsc {

namespace {

// ---------------------------------------------------------------------------
// Shared runtime: window.mortalsc = { configure, setParams, applyEdits, seek,
// elementsLayout, ready }. Reads the embedded manifest for defaults / element
// ids, applies user edits on the wrapper elements (.el) and leaves the
// template's own motion to window.__mscTemplate.render(t).
// ---------------------------------------------------------------------------
const char* kRuntimeJs = R"MOTION(
(function () {
  'use strict';
  function clamp01(x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
  function smooth(x) { x = clamp01(x); return x * x * (3 - 2 * x); }
  function ease(x) { x = clamp01(x); return 1 - Math.pow(1 - x, 3); }
  function seg(t, a, b) { if (b <= a) { return t >= b ? 1 : 0; } return clamp01((t - a) / (b - a)); }
  function back(x) { x = clamp01(x); var c = 1.70158; return 1 + (c + 1) * Math.pow(x - 1, 3) + c * Math.pow(x - 1, 2); }
  // The easing helpers are real globals: the template scripts call them
  // directly from render(t) (they run after this runtime is initialized).
  window.mortalscEase = window.ease = ease; window.mortalscSmooth = window.smooth = smooth;
  window.mortalscSeg = window.seg = seg; window.mortalscBack = window.back = back;

  var M = window.mortalsc = {};
  var manifest = JSON.parse(document.getElementById('mortalsc-manifest').textContent);
  var TPL = window.__mscTemplate;
  var defaults = {};
  for (var i = 0; i < manifest.params.length; i++) defaults[manifest.params[i].name] = manifest.params[i].default;
  var params = Object.assign({}, defaults);
  var edits = {};
  var cfg = {};
  var T = 0;

  function el(id) { return document.querySelector('[data-el="' + id + '"]'); }

  function setImage(e, dataUrl) {
    var img = e.querySelector('img[data-msc-image]');
    if (!img) return;
    var ph = e.querySelector('.ph-frame');
    if (dataUrl) {
      // Setting an identical src is skipped so a cached data URL never reloads
      // (and never flashes) between frames.
      if (img.getAttribute('src') !== dataUrl) img.src = dataUrl;
      img.style.display = 'block'; if (ph) ph.style.display = 'none';
    } else {
      img.removeAttribute('src'); img.style.display = 'none'; if (ph) ph.style.display = '';
    }
  }

  function applyCameraSlot() {
    var slot = el('camera-slot');
    if (!slot) return;
    var cs = cfg.cameraSlot;
    if (!cs || !cs.show || (!cs.cameraAvailable && !cs.editor)) { slot.classList.add('msc-unused'); return; }
    slot.classList.remove('msc-unused');
    slot.style.left = (cs.left * 100) + 'vw';
    slot.style.top = (cs.top * 100) + 'vh';
    slot.style.width = (cs.width * 100) + 'vw';
    slot.style.height = (cs.height * 100) + 'vh';
    slot.style.borderRadius = 'calc(min(100vw, 100vh) * 0.5 * ' + (cs.radius || 0) + ')';
    var label = slot.querySelector('.slot-label');
    if (label) label.style.display = cs.cameraAvailable ? 'none' : '';
    var frame = slot.querySelector('.slot-frame');
    if (frame) frame.style.background = cs.cameraAvailable ? 'transparent' : '';
  }

  function applyEdits() {
    for (var i = 0; i < manifest.elements.length; i++) {
      var id = manifest.elements[i].id, type = manifest.elements[i].type;
      if (type === 'camera-slot') continue;
      var e = el(id), d = edits[id];
      if (!e) continue;
      if (!d) {
        e.style.transform = ''; e.style.display = '';
        e.style.removeProperty('--msc-color'); e.style.fontWeight = '';
        if (type === 'image') setImage(e, null);
        continue;
      }
      if (d.hidden) { e.style.display = 'none'; continue; }
      e.style.display = '';
      e.style.transform = 'translate(' + (d.offsetX || 0) * 100 + 'vw, ' + (d.offsetY || 0) * 100 + 'vh) rotate(' +
        (d.rotationDeg || 0) + 'deg) scale(' + (d.scale || 1) + ')';
      if (d.color) e.style.setProperty('--msc-color', d.color); else e.style.removeProperty('--msc-color');
      e.style.fontWeight = d.fontWeight ? String(d.fontWeight) : '';
      if (type === 'image') setImage(e, d.imageDataUrl || null);
    }
    applyCameraSlot();
  }

  M.configure = function (c) { cfg = c || {}; applyEdits(); if (TPL.configure) TPL.configure(cfg); TPL.render(T); return true; };
  M.setParams = function (p) {
    p = p || {};
    params = Object.assign({}, defaults);
    for (var k in p) { if (Object.prototype.hasOwnProperty.call(p, k)) params[k] = p[k]; }
    TPL.applyParams(params);
    applyEdits();
    TPL.render(T);
    return true;
  };
  M.applyEdits = function (json) {
    var list = (typeof json === 'string') ? JSON.parse(json) : (json || []);
    edits = {};
    for (var i = 0; i < list.length; i++) edits[list[i].elementId] = list[i];
    applyEdits();
    TPL.render(T);
    return true;
  };
  M.seek = function (t) { T = Math.max(0, Number(t) || 0); TPL.render(T); return true; };
  M.elementsLayout = function () {
    var W = window.innerWidth, H = window.innerHeight, out = [];
    for (var i = 0; i < manifest.elements.length; i++) {
      var id = manifest.elements[i].id, type = manifest.elements[i].type, e = el(id);
      if (!e) continue;
      var hidden = e.classList.contains('msc-unused') || e.style.display === 'none';
      if (hidden) { out.push({ id: id, type: type, hidden: true, x: 0, y: 0, w: 0, h: 0 }); continue; }
      var r = e.getBoundingClientRect();
      out.push({ id: id, type: type, hidden: false, x: r.left / W, y: r.top / H, w: r.width / W, h: r.height / H });
    }
    return JSON.stringify(out);
  };
  M.manifest = manifest;
  M.templateId = manifest.id;
  M.time = function () { return T; };

  TPL.applyParams(params);
  applyEdits();
  TPL.render(0);
  M.ready = true;
})();
)MOTION";

const char* kCommonHead = R"MOTION(<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8"><title>mortalsc-motion</title>
<style>
html,body{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:transparent;color:#fff;font-family:"Segoe UI","Microsoft YaHei UI",system-ui,sans-serif;}
*{box-sizing:border-box}
:root{--u:min(1vw,1.7778vh);--accent:#5B8CFF}
.el{position:absolute;transform-origin:center center}
.anim{position:relative;will-change:transform,opacity}
.box>.anim{position:absolute;inset:0;display:block}
.msc-unused{display:none !important}
img[data-msc-image]{display:none;width:100%;height:100%;object-fit:cover}
.ph-frame{position:absolute;inset:0;display:flex;align-items:center;justify-content:center;border:calc(.14*var(--u)) dashed rgba(255,255,255,.35);border-radius:inherit;color:rgba(255,255,255,.55);font-size:calc(1.3*var(--u))}
[data-el="camera-slot"] .slot-frame{position:absolute;inset:0;border:calc(.3*var(--u)) solid rgba(255,255,255,.78);background:rgba(0,0,0,.22);box-shadow:0 calc(1*var(--u)) calc(4*var(--u)) rgba(0,0,0,.35)}
[data-el="camera-slot"] .slot-label{position:absolute;left:50%;top:50%;transform:translate(-50%,-50%);font-size:calc(1.4*var(--u));opacity:.7;white-space:nowrap}
)MOTION";

const char* kCommonTail = "\n</body></html>\n";

// Determinism guard carried by every document ahead of the template's own
// code (HtmlMotionDeterminismGuardCss / -Script): CSS animations and
// transitions are switched off, and reading a clock or a random source or
// scheduling a timer yields a constant / a no-op instead of a real value, so
// the same t always renders the same pixels. Frame callbacks and promises are
// left alone: the engine's own seek waits for them.
const char* kGuardCss = "*,*::before,*::after{animation:none!important;transition:none!important}\n";
const char* kGuardJs = R"MOTION((function () {
  'use strict';
  var zero = function () { return 0; };
  Date.now = zero;
  if (window.performance && performance.now) performance.now = zero;
  Math.random = function () { return 0.5; };
  var noop = function () { return 0; };
  window.setTimeout = noop;
  window.setInterval = noop;
})();
)MOTION";

std::string AssembleDocument(const std::string& css, const std::string& body, const std::string& manifestJson, const std::string& templateJs) {
    std::string doc;
    doc.reserve(8192 + css.size() + body.size() + manifestJson.size() + templateJs.size());
    doc += kCommonHead;
    doc += kGuardCss;
    doc += css;
    doc += "</style><script>\n";
    doc += kGuardJs;
    doc += "</script></head><body>\n";
    doc += body;
    doc += "\n<script type=\"application/json\" id=\"mortalsc-manifest\">";
    doc += manifestJson;
    doc += "</script>\n<script>\n";
    doc += templateJs;
    doc += "\n</script>\n<script>\n";
    doc += kRuntimeJs;
    doc += "\n</script>";
    doc += kCommonTail;
    return doc;
}

// ---------------------------------------------------------------------------
// chapter-opener
// ---------------------------------------------------------------------------
const char* kChapterOpenerCss = R"MOTION(
#bg{background:radial-gradient(120% 90% at 80% 10%,rgba(91,140,255,.35),transparent 60%),linear-gradient(135deg,#0B1024 0%,#141A3A 55%,#1E1655 100%)}
#grid{background-image:linear-gradient(rgba(255,255,255,.9) 1px,transparent 1px),linear-gradient(90deg,rgba(255,255,255,.9) 1px,transparent 1px);background-size:calc(6*var(--u)) calc(6*var(--u));opacity:.06}
[data-el="orb"]{left:68vw;top:56vh;width:24vw;height:24vw}
#orb{border-radius:50%;border:calc(.16*var(--u)) solid rgba(255,255,255,.28);box-shadow:inset 0 0 calc(6*var(--u)) rgba(91,140,255,.35)}
[data-el="chapter-number"]{left:8vw;top:15vh;font-weight:800;font-size:calc(24*var(--u));line-height:1;letter-spacing:-.02em;color:var(--msc-color,rgba(255,255,255,.16))}
[data-el="accent-bar"]{left:8.6vw;top:36.5vh;width:9vw;height:calc(.8*var(--u))}
#bar{background:var(--msc-color,var(--accent));border-radius:1vh;transform-origin:left center}
[data-el="title"]{left:8.5vw;top:40vh;width:84vw;font-weight:700;font-size:calc(7.2*var(--u));line-height:1.12;letter-spacing:.01em;color:var(--msc-color,#fff)}
[data-el="subtitle"]{left:8.7vw;top:56vh;width:70vw;font-size:calc(2.2*var(--u));line-height:1.5;color:var(--msc-color,#D7DCEA)}
[data-el="camera-slot"]{border-radius:calc(1.2*var(--u))}
)MOTION";

const char* kChapterOpenerBody = R"MOTION(
<div id="bg" style="position:absolute;inset:0"></div>
<div id="grid" style="position:absolute;inset:0"></div>
<div class="el box" data-el="orb" data-type="shape"><div class="anim" id="orb"></div></div>
<div class="el" data-el="chapter-number" data-type="text"><div class="anim" id="num-text">01</div></div>
<div class="el box" data-el="accent-bar" data-type="shape"><div class="anim" id="bar"></div></div>
<div class="el" data-el="title" data-type="text"><div class="anim" id="title-text">章节标题</div></div>
<div class="el" data-el="subtitle" data-type="text"><div class="anim" id="subtitle-text">这里是副标题说明</div></div>
<div class="el box" data-el="camera-slot" data-type="camera-slot"><div class="slot-frame"></div><div class="slot-label">摄像头</div></div>
)MOTION";

const char* kChapterOpenerManifest =
    "{\"id\":\"chapter-opener\",\"name\":\"章节开场卡\","
    "\"params\":[{\"name\":\"number\",\"type\":\"text\",\"default\":\"01\",\"label\":\"章节编号\"},"
    "{\"name\":\"title\",\"type\":\"text\",\"default\":\"章节标题\",\"label\":\"标题\"},"
    "{\"name\":\"subtitle\",\"type\":\"text\",\"default\":\"一句话说明本章内容\",\"label\":\"副标题\"},"
    "{\"name\":\"accent\",\"type\":\"color\",\"default\":\"#5B8CFF\",\"label\":\"强调色\"}],"
    "\"elements\":[{\"id\":\"chapter-number\",\"type\":\"text\",\"label\":\"章节编号\"},"
    "{\"id\":\"title\",\"type\":\"text\",\"label\":\"标题\"},"
    "{\"id\":\"subtitle\",\"type\":\"text\",\"label\":\"副标题\"},"
    "{\"id\":\"accent-bar\",\"type\":\"shape\",\"label\":\"强调线条\"},"
    "{\"id\":\"orb\",\"type\":\"shape\",\"label\":\"装饰圆环\"},"
    "{\"id\":\"camera-slot\",\"type\":\"camera-slot\",\"label\":\"摄像头画面\"}]}";

const char* kChapterOpenerJs = R"MOTION(
window.__mscTemplate = {
  applyParams: function (p) {
    document.getElementById('num-text').textContent = p.number;
    document.getElementById('title-text').textContent = p.title;
    document.getElementById('subtitle-text').textContent = p.subtitle;
    document.documentElement.style.setProperty('--accent', p.accent);
  },
  render: function (t) {
    var bg = document.getElementById('bg'), grid = document.getElementById('grid');
    var num = document.getElementById('num-text'), tt = document.getElementById('title-text'), st = document.getElementById('subtitle-text');
    var bar = document.getElementById('bar'), orb = document.getElementById('orb');
    var pBg = ease(seg(t, 0, 0.6));
    bg.style.opacity = pBg;
    bg.style.transform = 'scale(' + (1.08 - 0.08 * pBg) + ')';
    grid.style.opacity = 0.06 * smooth(seg(t, 0.2, 1.2));
    grid.style.backgroundPosition = (-t * 1.5) + 'vw ' + (-t * 1.0) + 'vh';
    var pN = ease(seg(t, 0.05, 0.9));
    num.style.transform = 'translateY(' + (1 - pN) * 18 + 'vh)';
    num.style.opacity = pN;
    var pB = ease(seg(t, 0.15, 0.65));
    bar.style.transform = 'scaleX(' + pB + ')';
    bar.style.opacity = pB > 0 ? 1 : 0;
    var pT = ease(seg(t, 0.25, 1.05));
    tt.style.transform = 'translateY(' + (1 - pT) * 6 + 'vh)';
    tt.style.opacity = pT;
    tt.style.filter = 'blur(' + (1 - pT) * 12 + 'px)';
    var pS = ease(seg(t, 0.55, 1.35));
    st.style.transform = 'translateX(' + (1 - pS) * -4 + 'vw)';
    st.style.opacity = pS;
    var pO = ease(seg(t, 0.3, 1.6));
    orb.style.transform = 'translateY(' + (1 - pO) * 10 + 'vh) scale(' + (0.6 + 0.4 * pO) + ')';
    orb.style.opacity = pO;
    var glow = 6 + Math.sin(t * 2) * 1.5;
    orb.style.boxShadow = 'inset 0 0 ' + glow + 'vw rgba(91,140,255,.35)';
  }
};
)MOTION";

// ---------------------------------------------------------------------------
// bullet-list
// ---------------------------------------------------------------------------
const char* kBulletListCss = R"MOTION(
:root{--cx:52vw;--cy:18vh;--cw:42vw}
[data-el="card"]{left:var(--cx);top:var(--cy);width:var(--cw);height:calc(17.8*var(--u))}
#card{border-radius:calc(2*var(--u));background:var(--msc-color,rgba(16,20,34,.86));border:calc(.1*var(--u)) solid rgba(255,255,255,.10);box-shadow:0 calc(2*var(--u)) calc(6*var(--u)) rgba(0,0,0,.35)}
[data-el="title"]{left:calc(var(--cx) + 2.6*var(--u));top:calc(var(--cy) + 2.0*var(--u));width:calc(var(--cw) - 5.2*var(--u));font-weight:700;font-size:calc(2.6*var(--u));line-height:1.3;color:var(--msc-color,#fff)}
[data-el^="badge-"]{width:calc(2.2*var(--u));height:calc(2.2*var(--u))}
[data-el^="badge-"] .anim{border-radius:50%;background:var(--msc-color,var(--accent));color:#0B1024;font-size:calc(1.3*var(--u));display:flex;align-items:center;justify-content:center}
[data-el^="line-"]{left:calc(var(--cx) + 5.8*var(--u));width:calc(var(--cw) - 8.6*var(--u));font-size:calc(1.9*var(--u));line-height:2.4;color:var(--msc-color,#E6E9F2);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
[data-el="badge-1"]{left:calc(var(--cx) + 2.6*var(--u));top:calc(var(--cy) + 6.4*var(--u))}
[data-el="line-1"]{top:calc(var(--cy) + 6.2*var(--u))}
[data-el="badge-2"]{left:calc(var(--cx) + 2.6*var(--u));top:calc(var(--cy) + 9.8*var(--u))}
[data-el="line-2"]{top:calc(var(--cy) + 9.6*var(--u))}
[data-el="badge-3"]{left:calc(var(--cx) + 2.6*var(--u));top:calc(var(--cy) + 13.2*var(--u))}
[data-el="line-3"]{top:calc(var(--cy) + 13.0*var(--u))}
[data-el="badge-4"]{left:calc(var(--cx) + 2.6*var(--u));top:calc(var(--cy) + 16.6*var(--u))}
[data-el="line-4"]{top:calc(var(--cy) + 16.4*var(--u))}
[data-el="camera-slot"]{border-radius:calc(1.2*var(--u))}
)MOTION";

const char* kBulletListBody = R"MOTION(
<div class="el box" data-el="card" data-type="shape"><div class="anim" id="card"></div></div>
<div class="el" data-el="title" data-type="text"><div class="anim" id="title-text">要点速览</div></div>
<div class="el box" data-el="badge-1" data-type="shape"><div class="anim" id="badge-1">1</div></div>
<div class="el" data-el="line-1" data-type="text"><div class="anim" id="line-1"></div></div>
<div class="el box" data-el="badge-2" data-type="shape"><div class="anim" id="badge-2">2</div></div>
<div class="el" data-el="line-2" data-type="text"><div class="anim" id="line-2"></div></div>
<div class="el box" data-el="badge-3" data-type="shape"><div class="anim" id="badge-3">3</div></div>
<div class="el" data-el="line-3" data-type="text"><div class="anim" id="line-3"></div></div>
<div class="el box" data-el="badge-4" data-type="shape"><div class="anim" id="badge-4">4</div></div>
<div class="el" data-el="line-4" data-type="text"><div class="anim" id="line-4"></div></div>
<div class="el box" data-el="camera-slot" data-type="camera-slot"><div class="slot-frame"></div><div class="slot-label">摄像头</div></div>
)MOTION";

const char* kBulletListManifest =
    "{\"id\":\"bullet-list\",\"name\":\"要点列表卡\","
    "\"params\":[{\"name\":\"title\",\"type\":\"text\",\"default\":\"要点速览\",\"label\":\"标题\"},"
    "{\"name\":\"items\",\"type\":\"lines\",\"default\":\"第一点：核心结论\\n第二点：关键步骤\\n第三点：注意事项\",\"label\":\"要点列表（每行一条，最多 4 条）\"},"
    "{\"name\":\"accent\",\"type\":\"color\",\"default\":\"#34D399\",\"label\":\"强调色\"}],"
    "\"elements\":[{\"id\":\"card\",\"type\":\"shape\",\"label\":\"卡片\"},"
    "{\"id\":\"title\",\"type\":\"text\",\"label\":\"标题\"},"
    "{\"id\":\"badge-1\",\"type\":\"shape\",\"label\":\"徽标 1\"},"
    "{\"id\":\"badge-2\",\"type\":\"shape\",\"label\":\"徽标 2\"},"
    "{\"id\":\"badge-3\",\"type\":\"shape\",\"label\":\"徽标 3\"},"
    "{\"id\":\"badge-4\",\"type\":\"shape\",\"label\":\"徽标 4\"},"
    "{\"id\":\"line-1\",\"type\":\"text\",\"label\":\"要点 1\"},"
    "{\"id\":\"line-2\",\"type\":\"text\",\"label\":\"要点 2\"},"
    "{\"id\":\"line-3\",\"type\":\"text\",\"label\":\"要点 3\"},"
    "{\"id\":\"line-4\",\"type\":\"text\",\"label\":\"要点 4\"},"
    "{\"id\":\"camera-slot\",\"type\":\"camera-slot\",\"label\":\"摄像头画面\"}]}";

const char* kBulletListJs = R"MOTION(
window.__mscTemplate = {
  lines: [],
  applyParams: function (p) {
    document.getElementById('title-text').textContent = p.title;
    document.documentElement.style.setProperty('--accent', p.accent);
    var items = (p.items || '').split('\n').map(function (s) { return s.trim(); }).filter(function (s) { return s.length > 0; });
    this.lines = items;
    var card = document.querySelector('[data-el="card"]');
    card.style.height = 'calc(' + (11.4 + items.length * 3.4) + '*var(--u))';
    for (var i = 1; i <= 4; i++) {
      var wrap = document.querySelector('[data-el="line-' + i + '"]'), badge = document.querySelector('[data-el="badge-' + i + '"]');
      if (i <= items.length) {
        wrap.classList.remove('msc-unused'); badge.classList.remove('msc-unused');
        document.getElementById('line-' + i).textContent = items[i - 1];
        document.getElementById('badge-' + i).textContent = String(i);
      } else {
        wrap.classList.add('msc-unused'); badge.classList.add('msc-unused');
      }
    }
  },
  render: function (t) {
    var card = document.getElementById('card'), tt = document.getElementById('title-text');
    var pC = ease(seg(t, 0, 0.5));
    card.style.opacity = pC;
    card.style.transform = 'translateY(' + (1 - pC) * 4 + 'vh)';
    var pT = ease(seg(t, 0.2, 0.7));
    tt.style.opacity = pT;
    tt.style.transform = 'translateX(' + (1 - pT) * -2 + 'vw)';
    for (var i = 1; i <= 4; i++) {
      var line = document.getElementById('line-' + i), badge = document.getElementById('badge-' + i);
      var a = 0.6 + (i - 1) * 0.45;
      var pL = ease(seg(t, a, a + 0.45));
      line.style.opacity = pL;
      line.style.transform = 'translateX(' + (1 - pL) * 2 + 'vw)';
      var pB = seg(t, a - 0.1, a + 0.35);
      badge.style.opacity = pB > 0 ? 1 : 0;
      badge.style.transform = 'scale(' + (pB > 0 ? 0.4 + 0.6 * back(pB) : 0.4) + ')';
    }
  }
};
)MOTION";

// ---------------------------------------------------------------------------
// code-explainer
// ---------------------------------------------------------------------------
const char* kCodeExplainerCss = R"MOTION(
:root{--cx:7vw;--cy:16vh;--cw:52vw}
[data-el="card"]{left:var(--cx);top:var(--cy);width:var(--cw);height:calc(33*var(--u))}
#card{border-radius:calc(1.6*var(--u));background:var(--msc-color,rgba(14,17,27,.92));border:calc(.1*var(--u)) solid rgba(255,255,255,.10);box-shadow:0 calc(2*var(--u)) calc(6*var(--u)) rgba(0,0,0,.4)}
.dots{position:absolute;left:calc(var(--cx) + 1.6*var(--u));top:calc(var(--cy) + 1.4*var(--u));display:flex;gap:calc(.7*var(--u))}
.dots i{display:block;width:calc(1*var(--u));height:calc(1*var(--u));border-radius:50%;background:#FF5F57}
.dots i:nth-child(2){background:#FEBC2E}
.dots i:nth-child(3){background:#28C840}
[data-el="title"]{left:calc(var(--cx) + 6.2*var(--u));top:calc(var(--cy) + 1.1*var(--u));width:calc(var(--cw) - 8*var(--u));font-size:calc(1.7*var(--u));line-height:1.6;color:var(--msc-color,rgba(255,255,255,.85));white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
[data-el="code"]{left:calc(var(--cx) + 2.4*var(--u));top:calc(var(--cy) + 5.0*var(--u));width:calc(var(--cw) - 4.8*var(--u));font-family:"Cascadia Mono",Consolas,"Courier New",monospace;font-size:calc(1.9*var(--u));line-height:1.9;color:var(--msc-color,#E6EDF3);white-space:pre}
.cl .ln{display:inline-block;width:2.2em;color:rgba(255,255,255,.28);text-align:right;margin-right:1.2em}
.cl .k{color:var(--accent)}
[data-el="note"]{left:calc(var(--cx) + 2.4*var(--u));top:calc(var(--cy) + 28.4*var(--u));width:calc(var(--cw) - 4.8*var(--u));font-size:calc(1.8*var(--u));line-height:1.6;color:var(--msc-color,rgba(255,255,255,.78))}
[data-el="image"]{left:calc(var(--cx) + var(--cw) + 2.4*var(--u));top:var(--cy);width:calc(100vw - var(--cx) - var(--cw) - 4.8*var(--u));height:calc(33*var(--u))}
#image{border-radius:calc(1.2*var(--u));overflow:hidden;background:rgba(14,17,27,.6);border:calc(.1*var(--u)) solid rgba(255,255,255,.10)}
[data-el="camera-slot"]{border-radius:calc(1.2*var(--u))}
)MOTION";

const char* kCodeExplainerBody = R"MOTION(
<div class="el box" data-el="card" data-type="shape"><div class="anim" id="card"></div></div>
<div class="dots"><i></i><i></i><i></i></div>
<div class="el" data-el="title" data-type="text"><div class="anim" id="title-text">快捷键讲解</div></div>
<div class="el" data-el="code" data-type="text"><div class="anim" id="code"></div></div>
<div class="el" data-el="note" data-type="text"><div class="anim" id="note-text"></div></div>
<div class="el box" data-el="image" data-type="image"><div class="anim" id="image"><img data-msc-image alt=""><div class="ph-frame">截图位</div></div></div>
<div class="el box" data-el="camera-slot" data-type="camera-slot"><div class="slot-frame"></div><div class="slot-label">摄像头</div></div>
)MOTION";

const char* kCodeExplainerManifest =
    "{\"id\":\"code-explainer\",\"name\":\"快捷键/代码讲解卡\","
    "\"params\":[{\"name\":\"title\",\"type\":\"text\",\"default\":\"快捷键讲解\",\"label\":\"标题\"},"
    "{\"name\":\"code\",\"type\":\"code\",\"default\":\"Ctrl+K  打开命令面板\\nCtrl+Shift+P  执行命令\\nAlt+Shift+↓  复制当前行\",\"label\":\"代码/快捷键（每行一条，最多 6 行）\"},"
    "{\"name\":\"note\",\"type\":\"text\",\"default\":\"按住 Ctrl 再按 K，随时唤起\",\"label\":\"说明\"},"
    "{\"name\":\"accent\",\"type\":\"color\",\"default\":\"#F59E0B\",\"label\":\"强调色\"}],"
    "\"elements\":[{\"id\":\"card\",\"type\":\"shape\",\"label\":\"卡片\"},"
    "{\"id\":\"title\",\"type\":\"text\",\"label\":\"标题\"},"
    "{\"id\":\"code\",\"type\":\"text\",\"label\":\"代码\"},"
    "{\"id\":\"note\",\"type\":\"text\",\"label\":\"说明\"},"
    "{\"id\":\"image\",\"type\":\"image\",\"label\":\"截图\"},"
    "{\"id\":\"camera-slot\",\"type\":\"camera-slot\",\"label\":\"摄像头画面\"}]}";

const char* kCodeExplainerJs = R"MOTION(
window.__mscTemplate = {
  rows: [],
  applyParams: function (p) {
    document.getElementById('title-text').textContent = p.title;
    document.getElementById('note-text').textContent = p.note;
    document.documentElement.style.setProperty('--accent', p.accent);
    var lines = (p.code || '').split('\n').map(function (s) { return s.trim(); }).filter(function (s) { return s.length > 0; });
    var code = document.getElementById('code');
    code.textContent = '';
    this.rows = [];
    for (var i = 0; i < lines.length; i++) {
      var m = lines[i].match(/^(.*?)(\s{2,})(.*)$/);
      var key = m ? m[1] : lines[i];
      var desc = m ? m[3] : '';
      var row = document.createElement('div');
      row.className = 'cl';
      var ln = document.createElement('span'); ln.className = 'ln'; ln.textContent = String(i + 1);
      var k = document.createElement('span'); k.className = 'k'; k.textContent = key;
      var d = document.createElement('span'); d.className = 'd'; d.textContent = desc;
      row.appendChild(ln); row.appendChild(k); row.appendChild(d);
      code.appendChild(row);
      this.rows.push({ key: key, desc: desc, k: k, d: d });
    }
    var card = document.querySelector('[data-el="card"]'), image = document.querySelector('[data-el="image"]');
    var h = 5.0 + lines.length * 3.61 + 4.2;
    card.style.height = 'calc(' + h.toFixed(2) + '*var(--u))';
    image.style.height = 'calc(' + h.toFixed(2) + '*var(--u))';
    document.querySelector('[data-el="note"]').style.top = 'calc(var(--cy) + ' + (5.0 + lines.length * 3.61 + 0.6).toFixed(2) + '*var(--u))';
  },
  render: function (t) {
    var card = document.getElementById('card'), tt = document.getElementById('title-text'), note = document.getElementById('note-text');
    var image = document.getElementById('image');
    var pC = ease(seg(t, 0, 0.45));
    card.style.opacity = pC;
    card.style.transform = 'translateY(' + (1 - pC) * 3 + 'vh)';
    var pT = ease(seg(t, 0.15, 0.55));
    tt.style.opacity = pT;
    var pI = ease(seg(t, 0.3, 0.8));
    image.style.opacity = pI;
    image.style.transform = 'scale(' + (0.96 + 0.04 * pI) + ')';
    for (var i = 0; i < this.rows.length; i++) {
      var a = 0.5 + i * 0.4;
      var pK = ease(seg(t, a, a + 0.25));
      var r = this.rows[i];
      r.k.style.opacity = pK;
      var pD = seg(t, a + 0.2, a + 0.7);
      r.d.textContent = r.desc.slice(0, Math.ceil(pD * r.desc.length));
    }
    var n = this.rows.length;
    var pN = ease(seg(t, 0.5 + n * 0.4 + 0.2, 0.5 + n * 0.4 + 0.7));
    note.style.opacity = pN;
    note.style.transform = 'translateY(' + (1 - pN) * 1.5 + 'vh)';
  }
};
)MOTION";

// ---------------------------------------------------------------------------
// ending-follow
// ---------------------------------------------------------------------------
const char* kEndingFollowCss = R"MOTION(
[data-el="card"]{left:20vw;top:24vh;width:44vw;height:52vh}
#card{border-radius:calc(2.4*var(--u));background:var(--msc-color,rgba(16,20,34,.86));border:calc(.1*var(--u)) solid rgba(255,255,255,.10);box-shadow:0 calc(3*var(--u)) calc(8*var(--u)) rgba(0,0,0,.4)}
[data-el="avatar"]{left:calc(42vw - 4*var(--u));top:calc(24vh + 3*var(--u));width:calc(8*var(--u));height:calc(8*var(--u))}
#avatar{border-radius:50%;overflow:hidden;background:rgba(255,255,255,.06);border:calc(.25*var(--u)) solid var(--msc-color,var(--accent))}
#avatar .ph-frame{border:none;font-size:calc(2.4*var(--u))}
[data-el="title"]{left:20vw;top:calc(24vh + 13.5*var(--u));width:44vw;text-align:center;font-weight:700;font-size:calc(4*var(--u));line-height:1.2;color:var(--msc-color,#fff)}
[data-el="subtitle"]{left:20vw;top:calc(24vh + 19*var(--u));width:44vw;text-align:center;font-size:calc(2*var(--u));line-height:1.5;color:var(--msc-color,rgba(255,255,255,.75))}
[data-el="btn-primary"]{left:calc(42vw - 16*var(--u));top:calc(24vh + 24*var(--u));width:calc(14.6*var(--u));height:calc(4.6*var(--u))}
[data-el="btn-secondary"]{left:calc(42vw + 1.4*var(--u));top:calc(24vh + 24*var(--u));width:calc(14.6*var(--u));height:calc(4.6*var(--u))}
#btn-primary,#btn-secondary{border-radius:calc(2.4*var(--u));display:flex;align-items:center;justify-content:center;font-size:calc(2*var(--u))}
#btn-primary{background:var(--accent);color:var(--msc-color,#0B1024);font-weight:700}
#btn-secondary{background:transparent;border:calc(.18*var(--u)) solid var(--accent);color:var(--msc-color,var(--accent))}
[data-el="camera-slot"]{border-radius:calc(1.2*var(--u))}
)MOTION";

const char* kEndingFollowBody = R"MOTION(
<div class="el box" data-el="card" data-type="shape"><div class="anim" id="card"></div></div>
<div class="el box" data-el="avatar" data-type="image"><div class="anim" id="avatar"><img data-msc-image alt=""><div class="ph-frame">头像</div></div></div>
<div class="el" data-el="title" data-type="text"><div class="anim" id="title-text">感谢观看</div></div>
<div class="el" data-el="subtitle" data-type="text"><div class="anim" id="subtitle-text">一键三连，下次不迷路</div></div>
<div class="el box" data-el="btn-primary" data-type="shape"><div class="anim" id="btn-primary">关注</div></div>
<div class="el box" data-el="btn-secondary" data-type="shape"><div class="anim" id="btn-secondary">点赞</div></div>
<div class="el box" data-el="camera-slot" data-type="camera-slot"><div class="slot-frame"></div><div class="slot-label">摄像头</div></div>
)MOTION";

const char* kEndingFollowManifest =
    "{\"id\":\"ending-follow\",\"name\":\"结尾关注卡\","
    "\"params\":[{\"name\":\"title\",\"type\":\"text\",\"default\":\"感谢观看\",\"label\":\"标题\"},"
    "{\"name\":\"subtitle\",\"type\":\"text\",\"default\":\"一键三连，下次不迷路\",\"label\":\"副标题\"},"
    "{\"name\":\"buttonPrimary\",\"type\":\"text\",\"default\":\"关注\",\"label\":\"主按钮文字\"},"
    "{\"name\":\"buttonSecondary\",\"type\":\"text\",\"default\":\"点赞\",\"label\":\"次按钮文字\"},"
    "{\"name\":\"accent\",\"type\":\"color\",\"default\":\"#FF6B6B\",\"label\":\"强调色\"}],"
    "\"elements\":[{\"id\":\"card\",\"type\":\"shape\",\"label\":\"卡片\"},"
    "{\"id\":\"avatar\",\"type\":\"image\",\"label\":\"头像\"},"
    "{\"id\":\"title\",\"type\":\"text\",\"label\":\"标题\"},"
    "{\"id\":\"subtitle\",\"type\":\"text\",\"label\":\"副标题\"},"
    "{\"id\":\"btn-primary\",\"type\":\"shape\",\"label\":\"主按钮\"},"
    "{\"id\":\"btn-secondary\",\"type\":\"shape\",\"label\":\"次按钮\"},"
    "{\"id\":\"camera-slot\",\"type\":\"camera-slot\",\"label\":\"摄像头画面\"}]}";

const char* kEndingFollowJs = R"MOTION(
window.__mscTemplate = {
  applyParams: function (p) {
    document.getElementById('title-text').textContent = p.title;
    document.getElementById('subtitle-text').textContent = p.subtitle;
    document.getElementById('btn-primary').textContent = p.buttonPrimary;
    document.getElementById('btn-secondary').textContent = p.buttonSecondary;
    document.documentElement.style.setProperty('--accent', p.accent);
  },
  render: function (t) {
    var card = document.getElementById('card'), avatar = document.getElementById('avatar');
    var tt = document.getElementById('title-text'), st = document.getElementById('subtitle-text');
    var bp = document.getElementById('btn-primary'), bs = document.getElementById('btn-secondary');
    var pC = ease(seg(t, 0, 0.5));
    card.style.opacity = pC;
    card.style.transform = 'scale(' + (0.94 + 0.06 * pC) + ')';
    var pA = seg(t, 0.25, 0.8);
    avatar.style.opacity = pA > 0 ? 1 : 0;
    avatar.style.transform = 'scale(' + (pA > 0 ? 0.3 + 0.7 * back(pA) : 0.3) + ')';
    var pT = ease(seg(t, 0.4, 0.9));
    tt.style.opacity = pT;
    tt.style.transform = 'translateY(' + (1 - pT) * 3 + 'vh)';
    var pS = ease(seg(t, 0.6, 1.1));
    st.style.opacity = pS;
    st.style.transform = 'translateY(' + (1 - pS) * 2 + 'vh)';
    var p1 = seg(t, 0.85, 1.25), p2 = seg(t, 1.0, 1.4);
    var pulse = t > 1.6 ? 1 + 0.035 * (0.5 + 0.5 * Math.sin((t - 1.6) * 4)) : 1;
    bp.style.opacity = p1 > 0 ? 1 : 0;
    bp.style.transform = 'scale(' + (p1 > 0 ? (0.6 + 0.4 * back(p1)) * pulse : 0.6) + ')';
    bs.style.opacity = p2 > 0 ? 1 : 0;
    bs.style.transform = 'scale(' + (p2 > 0 ? 0.6 + 0.4 * back(p2) : 0.6) + ')';
  }
};
)MOTION";

struct TemplateDoc {
    const char* id;
    const char* css;
    const char* body;
    const char* manifest;
    const char* js;
};

const std::array<TemplateDoc, 4>& Docs() {
    static const std::array<TemplateDoc, 4> docs = {{
        {"chapter-opener", kChapterOpenerCss, kChapterOpenerBody, kChapterOpenerManifest, kChapterOpenerJs},
        {"bullet-list", kBulletListCss, kBulletListBody, kBulletListManifest, kBulletListJs},
        {"code-explainer", kCodeExplainerCss, kCodeExplainerBody, kCodeExplainerManifest, kCodeExplainerJs},
        {"ending-follow", kEndingFollowCss, kEndingFollowBody, kEndingFollowManifest, kEndingFollowJs},
    }};
    return docs;
}

const TemplateDoc* FindDoc(const std::string& templateId) {
    for (const auto& d : Docs()) {
        if (templateId == d.id) return &d;
    }
    return nullptr;
}

} // namespace

const std::string& HtmlMotionRuntimeScript() {
    static const std::string script(kRuntimeJs);
    return script;
}

const char* HtmlMotionDeterminismGuardCss() {
    return kGuardCss;
}

const std::string& HtmlMotionDeterminismGuardScript() {
    static const std::string script(kGuardJs);
    return script;
}

namespace {

const std::array<std::string, 4>& Documents() {
    static const std::array<std::string, 4> docs = [] {
        std::array<std::string, 4> out{};
        const auto& sources = Docs();
        for (size_t i = 0; i < out.size(); ++i) {
            out[i] = AssembleDocument(sources[i].css, sources[i].body, sources[i].manifest, sources[i].js);
        }
        return out;
    }();
    return docs;
}

} // namespace

const std::string& HtmlMotionTemplateDocument(const std::string& templateId) {
    static const std::string empty;
    const auto& sources = Docs();
    for (size_t i = 0; i < sources.size(); ++i) {
        if (templateId == sources[i].id) return Documents()[i];
    }
    return empty;
}

std::string HtmlMotionTemplateManifestJson(const std::string& templateId) {
    const TemplateDoc* d = FindDoc(templateId);
    return d ? std::string(d->manifest) : std::string();
}

} // namespace mortalsc
