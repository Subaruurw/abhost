# ABHost

A/B リスニング用のシンプルな Windows 向け VST3 ホストです。VB-Audio Virtual Cable 経由で音楽アプリの音声を受け取り、任意の VST3 エフェクトプラグインを 1 つ通して出力デバイスへ送ります。

## 特徴

- **A/B 聴き比べ**: `Bypass` で素通しとプラグイン通過を即時切り替え
- **ホットリロード**: `Reload (Ctrl+R)` で再生を止めずにプラグインを再読み込み（試用版プラグインの再読み込みにも便利）
- **録音機能**: `Record (Ctrl+Shift+R)` で入力 (`_in.wav`)・出力 (`_out.wav`) の 32-bit float WAV とバイパス切替ログ (`_info.txt`) を `%USERPROFILE%\Music\ABHost` に保存
- **非破壊設定**: Windows の既定デバイスや音量は変更せず、設定は `%APPDATA%\ABHost\settings.ini` に保存

## 使い方

1. [VB-Audio Virtual Cable](https://vb-audio.com/Cable/) をインストールします。
2. [Releases](https://github.com/Subaruurw/abhost/releases) から `ABHost.exe` をダウンロードします（または下記の手順でビルドします）。
3. 音楽アプリの出力先を `CABLE Input (VB-Audio Virtual Cable)` にして再生します。
4. `ABHost.exe` を起動します。Input は自動で `CABLE Output` が選ばれます。
5. Output に使用したいヘッドホンやスピーカーを選択します（CABLE 系は初期選択されません）。
6. `Load plugin...` で `.vst3` ファイルを選択します（フォルダ形式の場合は `Folder...`）。
7. `Open plugin window` でプラグインの GUI を開きます。
8. `Start` で開始し、`Bypass` で素通しとプラグイン通過を切り替えて聴き比べます。

## ビルド

- **要件**: Windows 10/11、MSVC Build Tools（C++17 / x64）、[VST3 SDK 3.8.1](https://github.com/steinbergmedia/vst3sdk)（MIT）
- VST3 SDK を `third_party\vst3sdk` に配置します（`third_party/` は git 管理外）。
- PowerShell で次を実行します：

```powershell
.\build.ps1
```

ビルド成果物は `build\ABHost.exe` に出力されます（CRT は `/MT` 静的リンク）。

## テスト実行

```powershell
.\build\ABHost.exe --test <plugin.vst3> <seconds>
```

テスト結果は実行ファイルと同じフォルダの `test.log` に出力されます。

## ライセンス

[MIT License](LICENSE)
