ABHost - A/B リスニング用の小さなVST3ホスト

使い方
1. 音楽アプリの出力先を「CABLE Input (VB-Audio Virtual Cable)」にして再生する。
2. ABHost.exe を起動。Input は自動で「CABLE Output」になる。
3. Output に自分のヘッドホンを選ぶ (CABLE系は初期選択されない)。
4. 「Load plugin...」で .vst3 を選ぶ (フォルダ形式は「Folder...」)。
   「Open plugin window」でプラグインの画面を開く。
5. 「Start」で開始。「Bypass」で素通しとプラグイン通過を切り替えて聴き比べ。
6. 試用版プラグイン(5分で出力がノイズになるもの)は「Reload (Ctrl+R)」で
   再読み込み(音声は止まらず、その間は素通し。画面が開いていれば開き直す)。

設定は %APPDATA%\ABHost\settings.ini に保存されます。Windowsの既定デバイスや音量は変更しません。
ビルド: build.ps1 (MSVC Build Tools)。VST3 SDK 3.8.1 (MIT) は third_party\vst3sdk (git管理外)。
テスト: ABHost.exe --test <plugin.vst3> <seconds>  (build\test.log に結果)
