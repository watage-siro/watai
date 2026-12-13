# C1-3 ポン配線のビルド記録

2026-12-13、verify/c1-bot。基点は `945a5d2046858919bdb00361ad7b3c20cbf52119`。
変更後は未コミットの作業ツリーを使用した。ローカルの g++ 13.3.0、
Makefile 既定の `-std=c++17 -O3 -flto -Wall` で基点と変更後をビルドした。
コミット・外部への送信・測定 dispatch は行っていない。

| 変更後の実行ファイル | SHA-256 |
|---|---|
| build/sanma_bot | `18857f2499468077c256a064e84c7dc8db4d2aa175d394519db643b3d32be3de` |
| build/sim_run | `ad5ea8d8517301929388ae77446954507ad25dc97392c926e3bf94a91c2cbbc7` |

ポンは既定 OFF。`--ev-pon` で有効化し、`--no-ev-pon` で無効化する。
bot の `--heuristic` では無効。守備は既定 OFF、phase5 は既定 ON のまま。

## 基点との比較

- bot は `bot/smoke_input.jsonl` の応答と `BOT_TEST_RAW_OUT` に記録した
  1,271 行をそれぞれバイト比較して一致。両版とも case 4 と 8 だけが失敗。
- sim は両版で `--ev-defense --validate --log <path>` を使用した。
  OFF は `--games 5 --seed 42` で 2,839 イベントが一致。
  SHA-256 は `e8ac6afddebd48abe20c48e2826e651242e4ff91a6b0de190332b82c28444f06`。
- ON は `--games 1 --seed 13001213 --pon-log <path> --pon-census <path>` で
  517 イベントが一致。判断ログとセンサス各 6 件で全キーと計測時間以外の値が一致。
  評価 3 件、成立 1 件。ON・OFF とも違反、フォールバックは 0 件。
- `build/sim_fuzz --kyoku 100` は 13 半荘 102 局で違反、フォールバックとも 0 件。
