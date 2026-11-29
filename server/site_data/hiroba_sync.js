// Z-DON: sync Donder Hiroba scores to zdon (loaded by the "Z-DON 同步" bookmarklet from /me/import on a logged-in
// donderhiroba.jp tab; window.ZDON_HB = {key, base}). Only GET requests to Hiroba, as hiroba_scrape.js: nothing on the
// account changes. The score list pages (one per genre) name every chart played and its crown; score_detail.php is
// read only for a chart new since the last sync, whose crown changed, or that the recent plays name, so a second sync
// reads a few pages. The scores read are kept in this tab's localStorage (zdon_hb_<taikoNo>) and all of them are
// posted as a plain form to zdon's /me/import/hiroba-push, which shows them for the member to confirm.
(async () => {
  const cfg = window.ZDON_HB;
  if (!cfg || !cfg.key) return;
  if (location.hostname !== 'donderhiroba.jp') {
    alert('Z-DON：請在已登入的 donderhiroba.jp 分頁點這個書籤。');
    return;
  }
  if (window.ZDON_HB_RUNNING) return;
  window.ZDON_HB_RUNNING = true;

  const box = document.createElement('div');
  box.style.cssText = 'position:fixed;left:8px;right:8px;top:8px;z-index:2147483647;background:#1f1828;color:#fff;' +
    'font:14px/1.5 sans-serif;padding:12px 14px;border-radius:10px;box-shadow:0 4px 18px rgba(0,0,0,.4)';
  const msg = document.createElement('div');
  const stop = document.createElement('button');
  stop.textContent = '取消';
  stop.style.cssText = 'margin-top:8px;padding:4px 14px;border:0;border-radius:6px;background:#f94728;color:#fff';
  let cancelled = false;
  stop.onclick = () => { cancelled = true; };
  box.append(msg, stop);
  document.body.appendChild(box);
  const show = (t) => { msg.textContent = 'Z-DON 同步：' + t; };
  const end = (t) => { show(t); stop.textContent = '關閉'; stop.onclick = () => box.remove(); window.ZDON_HB_RUNNING = false; };

  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
  const get = async (url, tries = 3) => {
    for (let i = 0; ; i++) {
      if (cancelled) throw new Error('cancelled');
      try {
        const res = await fetch(url, { credentials: 'include' });
        if (res.url.includes('login')) throw new Error('logged out');
        if (!res.ok) throw new Error('HTTP ' + res.status);
        return new DOMParser().parseFromString(await res.text(), 'text/html');
      } catch (e) {
        if (i >= tries || e.message === 'logged out' || e.message === 'cancelled') throw e;
        await sleep(2000 * 2 ** i);
      }
    }
  };
  const txt = (el) => (el ? el.textContent.trim() : '');
  const num = (s) => (s == null || s === '' ? null : parseInt(String(s).replace(/[^\d-]/g, ''), 10));
  const imgNum = (img, re) => { const m = img && (img.getAttribute('src') || '').match(re); return m ? parseInt(m[1], 10) : null; };

  let keep = () => {};
  try {
    show('讀取個人資料…');
    const top = await get('mypage_top.php');
    const page = (top.querySelector('#content') || top.body).innerText || (top.querySelector('#content') || top.body).textContent;
    const taikoNo = (page.match(/太鼓番[：:]\s*(\d+)/) || [])[1] || '';
    const KEY = 'zdon_hb_' + (taikoNo || 'x');
    const saved = JSON.parse(localStorage.getItem(KEY) || 'null') || { list: {}, scores: {}, recentTop: null };
    keep = () => { try { localStorage.setItem(KEY, JSON.stringify(saved)); } catch (e) { /* full: next sync reads again */ } };

    // every chart played, with its crown on the list page: {"songNo/level": {no, level, title, mark}}
    const list = {};
    for (let genre = 1; genre <= 8; genre++) {
      show(`讀取曲目清單 ${genre}/8…`);
      const d = await get(`score_list.php?genre=${genre}`);
      for (const a of d.querySelectorAll('a[href*="score_detail.php"]')) {
        const m = (a.getAttribute('href') || '').match(/song_no=(\d+).*?level=(\d+)/);
        if (!m) continue;
        const img = a.querySelector('img');
        const mark = img ? (img.getAttribute('src') || '').replace(/^.*\//, '') : '';
        if (!/^crown_button_(?!none)/.test(mark)) continue;   // crown_button_<crown>_<badge>_640.png; none: not played
        const boxEl = a.closest('.contentBox');
        const title = txt(boxEl && boxEl.querySelector('.songName'));
        list[`${m[1]}/${m[2]}`] = { no: m[1], level: m[2], title, mark };
      }
      await sleep(150);
    }

    // the recent plays since the last sync: their charts are read again (a better score keeps the crown)
    const recentNames = new Set();
    let recentTop = saved.recentTop;
    const first = !Object.keys(saved.scores).length;   // every chart is read anyway: only the newest play is noted
    {
      for (let p = 1; p <= (first ? 1 : 30); p++) {
        show(`讀取最近的遊玩 第 ${p} 頁…`);
        const d = await get(`history_recent_score.php?page=${p}`);
        const items = [...d.querySelectorAll('.scoreUser')].map((u) => ({
          name: txt(u.querySelector('.songNameTitleScore h2')),
          level: imgNum(u.querySelector('.levelIcon'), /icon_course02_(\d+)_/),
          score: num(txt(u.querySelector('.scoreScore'))) }));
        if (!items.length) break;
        const keyOf = (it) => JSON.stringify(it);
        if (p === 1) recentTop = keyOf(items[0]);
        let reached = false;
        for (const it of items) {
          if (keyOf(it) === saved.recentTop) { reached = true; break; }
          recentNames.add(it.name + '/' + it.level);
        }
        if (reached) break;
        await sleep(150);
      }
    }

    const todo = Object.entries(list).filter(([k, c]) => {
      const old = saved.list[k];
      const have = saved.scores[c.no] && saved.scores[c.no].levels && saved.scores[c.no].levels[c.level];
      return !have || !old || old.mark !== c.mark || recentNames.has((have && saved.scores[c.no].title) + '/' + c.level) ||
        recentNames.has(c.title + '/' + c.level);
    }).map(([, c]) => c);

    let done = 0;
    const worker = async () => {
      while (todo.length && !cancelled) {
        const c = todo.shift();
        try {
          const dd = await get(`score_detail.php?song_no=${c.no}&level=${c.level}`);
          const g = (cls) => num(txt(dd.querySelector(`.scoreDetailTable .${cls} span`)));
          const s = (saved.scores[c.no] ||= { title: '', levels: {} });
          s.title = txt(dd.querySelector('.songNameTitleScore h2')) || c.title || s.title;
          s.levels[c.level] = { crown: imgNum(dd.querySelector('img.crown'), /crown_large_(\d+)_/) || 0, score: g('high_score'),
            good: g('good_cnt'), ok: g('ok_cnt'), bad: g('ng_cnt'), maxCombo: g('combo_cnt'), roll: g('pound_cnt') };
          saved.list[`${c.no}/${c.level}`] = c;
        } catch (e) {
          if (e.message === 'logged out' || e.message === 'cancelled') throw e;
        }
        done++;
        show(`讀取成績 ${done}/${done + todo.length}…`);
        if (done % 20 === 0) keep();
        await sleep(150);
      }
    };
    await Promise.all([worker(), worker(), worker()]);
    if (cancelled) throw new Error('cancelled');
    saved.recentTop = recentTop;
    keep();

    const n = Object.values(saved.scores).reduce((a, s) => a + Object.keys(s.levels).length, 0);
    if (!n) { end('沒有讀到任何成績。'); return; }
    show(`送出 ${n} 個譜面的成績到 Z-DON…`);
    const f = document.createElement('form');
    f.method = 'post';
    f.action = cfg.base + '/me/import/hiroba-push';
    f.acceptCharset = 'UTF-8';
    const field = (name, value) => { const t = document.createElement('textarea'); t.name = name; t.value = value; t.hidden = true; f.appendChild(t); };
    field('key', cfg.key);
    field('data', JSON.stringify({ taikoProfile: { taikoNo }, scores: saved.scores }));
    document.body.appendChild(f);
    f.submit();
  } catch (e) {
    keep();
    if (e.message === 'cancelled') end('已取消（讀過的會留著，下次從這裡繼續）。');
    else if (e.message === 'logged out') end('請先登入 Donder Hiroba 再點書籤。');
    else end('發生錯誤：' + e.message);
  }
})();
