# Z-DON

Z-DON 是 [YataiDON](https://github.com/Yonokid/YataiDON) 的分支，**完全由 AI 開發**，目標是極致的效能優化與新功能。
不受上游「過度優化」「維護成本」等考量限制：上游不收的優化（例如 #297 預讀）在這裡可以做，但一樣要量測證明有效。

## Repo 與上游

- 位置：`D:\GitHubRepos\Z-DON`，分支 `main`，起點為上游 master `0f313b0`（2026-10-18）。
- `origin` = Yonokid/YataiDON，**只 fetch，永遠不 push**；定期 `git fetch origin && git merge origin/master`。
- 上游到 `9b62edba`（2026-12-27）的 112 個 commit 已逐一看過、手動挑選（沒有合併，見 roadmap 2026-12-27）。
- 目前同步到上游 master `ae46d93a`（2026-12-23，bgfx 後端拆檔、咚的外框修正、動作資料共用，見 roadmap「合併上游 ae46d93a」）；前一次 `ab9218a8`（2026-12-22，見 roadmap「合併上游 ab9218a8」）；前一次 `4b83f067`（2026-12-17，線上對戰、暫停選單模式切換、服裝預設、歌曲檔案管理、Discord RPC；**上游重寫過歷史**，先 `git merge -s ours --allow-unrelated-histories 17508489`（樹同 da3b849a）接上祖先再合併，上游的線上對戰要它的伺服器，Z-DON 不啟用，見 roadmap「合併上游 4b83f067」）；前一次 `da3b849a`（2026-12-05，設定改成共用欄位表、`Updater` 取代 SkinUpdater、`ScriptedAnimation` 取代各個 Lua 動畫包裝與 Z-DON 的 EndingAnimation、結算畫面玩家集合、分歧指示器統一、iOS 原生解析度；Z-DON 自己的設定欄位放 `src/libs/file/zdon_config_fields.h`（由上游的 `config_fields.h` 結尾呼叫），遊戲自更新 `game_updater` 在 Z-DON 不啟動，見 roadmap「合併上游 da3b849a」）；前一次 `56d28a25`（2026-11-29，版本 1.1.1、名字登錄、大咔收資料夾、多難度排行、輸入／選曲重構，見 roadmap「合併上游 56d28a25」）；前一次 `6aaf9dec`（2026-11-25，獎牌、選項畫面偏移、記憶體配置；上游「畫面跳過的貼圖資料夾」在 Z-DON 是延後載入，選曲不收畫面外丟文字與每秒 Lua GC，見 roadmap「合併上游 6aaf9dec」）；前一次 `dd478af2`（2026-11-23，觸控、線上抓歌、Switch 2、第 3 代 navigator、global_data 重構；`<名稱>_start` 前奏循環音效在 Z-DON 是另存一段 PCM（sound::intro），本體照舊漸進解碼；新 navigator 的 Lua `draw_genre_bg(gb)` 介面不相容舊 skin，Green 系 skin 要跟著上游 skin 更新；上游文字建置池與貼圖載入改動沒收，見 roadmap「合併上游 dd478af2」）；前一次 `1cd3844`（2026-11-15，演奏對戰 enso battle、暫停選單、帳號歌單 #381、QR、讀卡機 libnfc、toast；暫停選單是 Z-DON 的那個，skin 有 `pause_menu.lua` 時由它畫；暫停過的一局照上游不存成績；新相依 qrcodegen／libfacedetection 要用 `-DFETCHCONTENT_FULLY_DISCONNECTED=OFF` 抓一次，見 merge 訊息）；前一次 `5dacd26`（2026-11-09，段位成績上傳、難度名稱、語言選擇、連打 Lua；skin 有 `bubble_unfold` 或在 Z-DON AI 舞台時，連打仍由 Z-DON C++ 畫，見 merge 訊息）；前一次 `09db50f`（2026-11-08，訪客模式、獎牌、活動、共用薬玉；上游 e56c73e 的 JudgeCore 判定重構與 Lua song info 沒有採用，Player 維持 Z-DON 版，見 merge 訊息）；前一次 `0ed42ec`（2026-11-06，上游 AI 對戰＋わいわい＋商店＋總結算＋活動＋Switch，見 merge 014454c 訊息與 roadmap「合併上游 0ed42ec」：兩套 AI 對戰並存，skin 有 `ai_support_menu` Lua 走上游的、否則走 Z-DON 的；前一次 `3910153`（2026-11-02，gfx 抽象層＋libs 子資料夾＋教學＋PS5，見 merge fa477c3 訊息）；再前 `29620bd` 2026-10-23，raylib 包裝重構＋輸入改 SDL；前一次 `ef867fb`、再前 `5e1b04d`）。`29620bd` 合併後：測試假按鍵 YATAIDON_FAKE_KEYS 仍收 raylib 鍵碼、在 dev_inject_key 轉成 SDL scancode；上游 cf9dcf9 拿掉 Lua `blend`（additive），畫面比對的背景光暈、煙火、皇冠閃光差異來自這裡。`ef867fb`（2026-10-22）`ef867fb` 合併時響度、skin 更新器、TJA 衝突照使用者決定用上游版（見 roadmap「合併上游 ef867fb」）；`.clang-tidy` 又多了 default-member-init／nullptr／override／else-after-return／redundant-lambda-parameter-list／performance-* 檢查。`bde4201` 合併時的重點：含 f2e1174「PlaybackClock＋歌曲生命週期」重構（`clock.position()` 取代 `ms_from_start`，`unload_song()`/`stop_song_audio()`），以及 `.clang-tidy` 新增的 modernize/readability 檢查。
  合併時 Z-DON 自己的程式也要套上同樣的轉換：`pip install clang-tidy==23.1.3`，用 build 的 `compile_commands.json`（只留 `src/*.cpp`）跑那幾個檢查、`-extra-arg=--target=x86_64-w64-mingw32`；modernize-use-ranges 的自動修正在這環境會留下 `,,`，要手動清。上游自己沒改到的 Windows 專用行（CI 只跑 Linux）保持上游原樣。
- 合併上游時，Z-DON 刻意刪掉的檔案（`navigation_load.*`、`song_library*`、`online_battle.*` 等，見 roadmap「精簡程式碼」）保持刪除；box.def 解析在 `box_def_parser.*`。
- `yataidon-local` = `D:/GitHubRepos/YataiDON`（wip-all 等本機分支），要搬舊修正時從這裡 cherry-pick。
- GitHub：公開 repo https://github.com/GanYiZhong/Z-DON（remote `github`），2026-11-18 起是 Yonokid/YataiDON 的 fork（原本的 fork GanYiZhong/YataiDON 改名而來，留有舊的上游 PR 分支；2026-11-13 建的獨立 repo 改名為 Z-DON-old），預設分支 `main`，只推 `main`。
- 不從這個 repo 對上游開 PR（上游 PR 照舊走 YataiDON / YataiDON_bm）。
- 授權維持 GPL-3.0（LICENSE 不動），公開時須註明源自 YataiDON。

## 相容性原則（為了能持續合併上游）

- 保持與上游 skin 格式、`scores.db`、`config.toml` 相容：上游/ESE 的 skin 必須能直接用。
- 新功能預設關閉或以設定開關控制；不相容的格式改動要先問。
- 盡量把 Z-DON 的程式放在新檔案或小範圍改動，減少合併衝突。

## 建置

```bash
export PATH=/c/msys64/mingw64/bin:$PATH   # 少了這行 gcc 會靜默失敗
cd build && nice -n 10 cmake --build . -j 16   # 56 logical CPUs; -j 4 made builds needlessly slow
```

- Release 預設開 LTO（完整連結數分鐘）；開發中可 `cmake . -DZDON_LTO=OFF` 加快，**量效能和交付前要切回 ON**。
- PGO（`-DZDON_PGO=OFF|GEN|USE`，預設 OFF）：`bash tools/build_pgo.sh` 一次做完「無 LTO 插樁版 → 自動隱藏跑訓練（標題/選曲捲動/段位/3 張譜 auto 到結果，約 10 分鐘）→ LTO＋`-fprofile-use` 重建」，profile 在 `build/pgo-data`；跑完 build 目錄停在 USE，改回 `cmake -DZDON_PGO=OFF .`。2026-10-19 量測（240 fps 上限 FRAME_STATS、fixed-step 執行時間）**沒有可量到的增益**，所以交付版不用 PGO。插樁版不能開 LTO（GCC 16.2 MinGW 連結錯誤 `two or more sections for .gnu.lto___gcov_...`）。
- 改完 `src/` 要跑 clang-format（上游 CI 用 23.1.3 `--dry-run --Werror`）：
  `"$APPDATA/Python/Python313/Scripts/clang-format.exe" -i $(cygpath -m <file>)`
- 建置好就停，**不要自動啟動遊戲測試**（使用者可能正在玩）；需要時先 `tasklist` 確認。

## 效能工作的規則

- 使用者 2026-10-19：不必每項都堅持量冷/熱硬碟，**做了、沒壞就好**（行為/畫面比對才是必要的）；有現成量測工具時順手量即可。
- 冷硬碟測試架：skin 以 `robocopy /J` 從 `E:\yd_src\Skins` 複製到 `G:\yd_hddtest`（Toshiba HDD），再跑遊戲量畫面載入。
- 已證實無效、不要再試：
  - 單一執行緒依序讀檔（冷硬碟 1.1–1.6 s → 2.1–2.3 s；硬碟靠 NCQ 重排多個同時的讀取）。
  - Lua bytecode 快取（冷硬碟反而變慢，多了小檔 I/O）。
- 額外執行緒用背景優先權、記憶體要有上限；不要增加小檔案 I/O。

## 待辦

見 [docs/ZDON_ROADMAP.md](docs/ZDON_ROADMAP.md)。
