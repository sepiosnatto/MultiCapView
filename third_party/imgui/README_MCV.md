# Dear ImGui（取り込みメモ）

- バージョン: **v1.93.1**（master ブランチのリリース。docking 版ではない）
- 取得元: https://github.com/ocornut/imgui （タグ `v1.93.1` の配布 zip から必要なファイルだけを配置）
- 配置しているもの: 本体（imgui.cpp / imgui_draw.cpp / imgui_tables.cpp / imgui_widgets.cpp とヘッダー一式）と、バックエンド `imgui_impl_win32` / `imgui_impl_dx11`
- 入れていないもの: `imgui_demo.cpp`（デモは不要なため）、examples / docs / misc
- ライセンス: MIT（`LICENSE.txt` を同梱）
- 用途: MCV では右クリックメニューの表示にだけ使う（フェーズ1）。更新するときは同じ手順でファイルを差し替え、バージョンをこのメモに残すこと
