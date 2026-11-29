// Z-DON: sync Donder Hiroba scores to zdon (loaded by the "Z-DON 同步" bookmarklet from /me/import on a logged-in
// donderhiroba.jp tab; window.ZDON_HB = {key, base}). Only GET requests to Hiroba, as hiroba_scrape.js: nothing on the
// account changes. The score list pages (one per genre) name every chart played and its crown; score_detail.php is
// read only for a chart new since the last sync, whose crown changed, or that the recent plays name, so a second sync
// reads a few pages. The scores read are kept in this tab's localStorage (zdon_hb_<taikoNo>) and all of them are
// posted as a plain form to zdon's /me/import/hiroba-push, which shows them for the member to confirm.
(async () => {
  const cfg = window.ZDON_HB;
  if (!cfg || !cfg.key) return;
  // the page's language (ZDON_HB.lang, from the zdon page the bookmarklet was dragged from)
  const MSG = {
    'zh-Hant': { here: 'Z-DON：請在已登入的 donderhiroba.jp 分頁點這個書籤。', cancel: '取消', close: '關閉', head: 'Z-DON 同步：',
      profile: '讀取個人資料…', list: '讀取曲目清單 {0}/8…', recent: '讀取最近的遊玩 第 {0} 頁…', scores: '讀取成績 {0}/{1}…',
      none: '沒有讀到任何成績。', send: '送出 {0} 個譜面的成績到 Z-DON…', cancelled: '已取消（讀過的會留著，下次從這裡繼續）。',
      login: '請先登入 Donder Hiroba 再點書籤。', error: '發生錯誤：' },
    'zh-Hans': { here: 'Z-DON：请在已登录的 donderhiroba.jp 标签页点这个书签。', cancel: '取消', close: '关闭', head: 'Z-DON 同步：',
      profile: '读取个人资料…', list: '读取曲目列表 {0}/8…', recent: '读取最近的游玩 第 {0} 页…', scores: '读取成绩 {0}/{1}…',
      none: '没有读到任何成绩。', send: '发送 {0} 个谱面的成绩到 Z-DON…', cancelled: '已取消（读过的会保留，下次从这里继续）。',
      login: '请先登录 Donder Hiroba 再点书签。', error: '发生错误：' },
    en: { here: 'Z-DON: click this bookmark on a donderhiroba.jp tab where you are logged in.', cancel: 'Cancel', close: 'Close',
      head: 'Z-DON sync: ', profile: 'Reading your profile…', list: 'Reading the song lists {0}/8…',
      recent: 'Reading recent plays, page {0}…', scores: 'Reading scores {0}/{1}…', none: 'No scores were found.',
      send: 'Sending the scores of {0} charts to Z-DON…', cancelled: 'Cancelled (what was read is kept; the next sync goes on from here).',
      login: 'Log in to Donder Hiroba first, then click the bookmark.', error: 'Something went wrong: ' },
    ja: { here: 'Z-DON：ログイン済みの donderhiroba.jp のタブでこのブックマークをクリックしてください。', cancel: 'キャンセル', close: '閉じる',
      head: 'Z-DON 同期：', profile: 'プロフィールを読み込み中…', list: '曲リストを読み込み中 {0}/8…',
      recent: '最近のプレイを読み込み中（{0} ページ目）…', scores: 'スコアを読み込み中 {0}/{1}…', none: 'スコアが見つかりませんでした。',
      send: '{0} 譜面のスコアを Z-DON に送信中…', cancelled: 'キャンセルしました（読み込んだ分は保存され、次回はここから続けます）。',
      login: '先に Donder Hiroba にログインしてから、ブックマークをクリックしてください。', error: 'エラーが発生しました：' },
    ko: { here: 'Z-DON: 로그인된 donderhiroba.jp 탭에서 이 북마크를 클릭하세요.', cancel: '취소', close: '닫기', head: 'Z-DON 동기화: ',
      profile: '프로필을 읽는 중…', list: '곡 목록을 읽는 중 {0}/8…', recent: '최근 플레이를 읽는 중 ({0}페이지)…',
      scores: '점수를 읽는 중 {0}/{1}…', none: '읽어 온 점수가 없습니다.', send: '{0}개 채보의 점수를 Z-DON으로 보내는 중…',
      cancelled: '취소했습니다 (읽은 내용은 남아 있어 다음에 여기서 이어집니다).', login: '먼저 Donder Hiroba에 로그인한 뒤 북마크를 클릭하세요.',
      error: '오류가 발생했습니다: ' },
  };
  const L = MSG[cfg.lang] || MSG['zh-Hant'];
  const t = (k, ...a) => L[k].replace(/\{(\d)\}/g, (_, i) => a[+i]);
  if (location.hostname !== 'donderhiroba.jp') {
    alert(t('here'));
    return;
  }
  if (window.ZDON_HB_RUNNING) return;
  window.ZDON_HB_RUNNING = true;

  const box = document.createElement('div');
  box.style.cssText = 'position:fixed;left:8px;right:8px;top:8px;z-index:2147483647;background:#1f1828;color:#fff;' +
    'font:14px/1.5 sans-serif;padding:12px 14px;border-radius:10px;box-shadow:0 4px 18px rgba(0,0,0,.4)';
  const msg = document.createElement('div');
  const stop = document.createElement('button');
  stop.textContent = t('cancel');
  stop.style.cssText = 'margin-top:8px;padding:4px 14px;border:0;border-radius:6px;background:#f94728;color:#fff';
  let cancelled = false;
  stop.onclick = () => { cancelled = true; };
  box.append(msg, stop);
  document.body.appendChild(box);
  const show = (m) => { msg.textContent = t('head') + m; };
  const end = (m) => { show(m); stop.textContent = t('close'); stop.onclick = () => box.remove(); window.ZDON_HB_RUNNING = false; };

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
    show(t('profile'));
    const top = await get('mypage_top.php');
    const page = (top.querySelector('#content') || top.body).innerText || (top.querySelector('#content') || top.body).textContent;
    const taikoNo = (page.match(/太鼓番[：:]\s*(\d+)/) || [])[1] || '';
    const KEY = 'zdon_hb_' + (taikoNo || 'x');
    const saved = JSON.parse(localStorage.getItem(KEY) || 'null') || { list: {}, scores: {}, recentTop: null };
    keep = () => { try { localStorage.setItem(KEY, JSON.stringify(saved)); } catch (e) { /* full: next sync reads again */ } };

    // every chart played, with its crown on the list page: {"songNo/level": {no, level, title, mark}}
    const list = {};
    for (let genre = 1; genre <= 8; genre++) {
      show(t('list', genre));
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
        show(t('recent', p));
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
        show(t('scores', done, done + todo.length));
        if (done % 20 === 0) keep();
        await sleep(150);
      }
    };
    await Promise.all([worker(), worker(), worker()]);
    if (cancelled) throw new Error('cancelled');
    saved.recentTop = recentTop;
    keep();

    const n = Object.values(saved.scores).reduce((a, s) => a + Object.keys(s.levels).length, 0);
    if (!n) { end(t('none')); return; }
    show(t('send', n));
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
    if (e.message === 'cancelled') end(t('cancelled'));
    else if (e.message === 'logged out') end(t('login'));
    else end(t('error') + e.message);
  }
})();
