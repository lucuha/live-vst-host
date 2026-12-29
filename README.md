# Live Guitar Host

Windows x64 向けの、ギターのライブ演奏用 VST2 / VST3 ホストです。

## ビルド

Visual Studio 2022 の C++ デスクトップ開発、Windows SDK、CMake 3.22 以降、Git を用意します。

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel 4
ctest --test-dir build -C Release --output-on-failure
```

JUCE は固定コミットから取得します。取得済みのソースを使うには
`-DLIVEHOST_JUCE_DIR=C:/path/to/JUCE` を指定します。
`-DLIVEHOST_ASIO=OFF` で ASIO なしのビルドができます。
ASIO を選ぶ場合はオーディオインターフェースの対応ドライバーを別途用意してください。
プラグインやデバイスドライバーは同梱しません。
ホスト本体は [AGPLv3](LICENSE) です。依存物には個別のライセンスが適用されます。[第三者ソフトウェアと商標の通知](NOTICE.md)を参照してください。

## 使い方

1. **Audio + MIDI** で WASAPI（共有または排他）／ASIO とギター入力を選択します。
2. **Add VST** またはエクスプローラーからのドラッグ＆ドロップで、信頼できる VST3 または Windows x64 の VST2 エフェクト（`.dll`）を追加します。チェーンの上下移動、バイパス、個別エディターが使えます。
3. **Save** で番号付きのプリセットを保存します。再起動やデバイス変更後は、MIDI で使う番号を **Preload** して、準備済み表示を確認します。MIDI PC は生の番号 0〜127、キー 1〜8 は現在のバンクです。
4. 出力を絞ってミュートを解除。アプリにフォーカスがある状態で Esc を押すと緊急ミュートです。

アプリは `build/LiveVstHost_artefacts/Release/Live Guitar Host.exe` に生成されます。
旧版を閉じてから起動してください。旧版のプリセット・MIDI割り当て・機器設定は従来と同じ `%APPDATA%\LiveVstHost` から読み込みます。移動や再作成は不要です。
プリセットではローカルのファイルパスを使うため、別PCへ持ち運ぶ際はすべてのプラグインが同じ場所に必要です。どちらの形式もホスト内で実行され、隔離されません。

自動テストは起動、切替、合成音での音声処理を検証します。信頼できる手元の VST3 を
`-DLIVEHOST_TEST_PLUGIN=C:/absolute/path/Effect.vst3` で指定すると、
ロード・音声処理・保存復元・MIDI呼び出しも検証します。

Windows x64 配布版の実行には [Microsoft Visual C++ x64 ランタイム](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist) が必要です。

### VST2 DLL
Windows x64 の `VSTPluginMain` エクスポートを持つエフェクトを、VST3 と同じチェーンで使用できます。32 bit、ARM64、楽器、`main` のみの旧DLLは対象外です。フォルダを一括スキャンせず、選んだファイルだけを確認します。一般の DLL や異なる CPU 用の DLL はコード実行前に拒否します。エクスポート確認は安全性の保証ではないので、出所を信頼できるプラグインだけを選んでください。

別のプラグイン ID の DLL で同じパスのファイルが置き換えられた場合、保存済みの状態を読み込まずエラーにします。保存値がエフェクトでも、実際にロードしたプラグインが楽器なら適用しません。

Windows の CTest は同梱のソースからテスト用ゲイン DLL をビルドし、音声処理・プリセット再読込・MIDI・並列ルートも検証します。ホストにテスト用プラグインは同梱しません。互換ヘッダーの出典とライセンスは [FST](third_party/fst/README.md) を参照してください。

| 機能要求（FR） | 形式判定・事前検査 | JUCE ホスト | 選択・復元 |
| --- | :---: | :---: | :---: |
| 一般 DLL と非 x64 をロード前に除外 | X | 0 | 0 |
| VST2 エフェクトを既存チェーンで処理 | X | X | 0 |
| 追加・再読込時に同じ形式を選択 | X | X | X |

## ライブでの注意

- 初回は出力を下げた状態で、入力・出力デバイス、チャンネルを設定してからミュートを解除してください。ドライバーのダイレクトモニターと同時に使うと原音が二重に聞こえます。
- まず 48 kHz / 128 サンプルから始め、音切れがなければバッファを下げます。プラグインの設定でレイテンシーが変わる場合があります。
- 表示するレイテンシーはドライバー報告値とプラグイン報告値による推定で、アナログ往復の実測ではありません。
- MIDI で使うプリセットは本番前に準備してください。切替中は一時的に両チェーンを処理するため、CPU に余裕を残してください。任意のプラグイン・ドライバーで無音切れを保証するものではありません。
- 実際のASIO機器入力と物理MIDIフットスイッチによる演奏テストは別途必要です。

## 0.1.1 の変更

- デバイス切断・再起動時は出力をミュートし、新しい設定でチェーンが準備できるまでは解除しません。
- プリセット名を編集中も Esc でミュートできます。再準備が必要なスロットの Ready 表示を更新します。
- 非有限の入力サンプルはプラグインに渡す前に無音へ置き換えます。

## 0.2.0 の変更

- **Auto-resume** は既定でオフです。オンの場合、演奏中に停止したオーディオ機器が同じドライバーと入出力・オーディオ設定で戻れば、待ち時間の上限なしで出力を復帰します。手動ミュートや Audio + MIDI を開いた場合は、手動で解除するまでミュートのままです。アプリ起動時に自動解除せず、ドライバーが復帰しない場合は機器を選び直してください。
- プリセット欄の **Export XML** で選んだスロットの保存済みプリセットをバックアップできます。**Import XML** で選んだスロットへ読み込みます。読み込みだけでは今の音は切り替わりません。**Recall** または MIDI PC で呼び出してください。
- XML にプラグイン本体は含まれません。復元先でも、保存時と同じ場所に対応するプラグインが必要です。信頼できる XML だけを読み込んでください。

## 0.3.0: MIDI Learn

1. **Audio + MIDI** でペダルの入力ポートを有効にします。
2. エフェクト行の **MIDI → Learn by turning a plug-in knob** を選び、プラグインのつまみを動かします。認識しない場合は **Choose parameter instead** から選べます。
3. 「Move MIDI pedal」と表示されたら、ペダルを動かします。最初の CC は登録のみで、次に動かしたときに値が反映されます。
4. **Save** で保存します。割り当てはプリセットごとで、Export / Import XML にも含まれます。解除は **MIDI → Remove assignment** の後に保存します。

MIDI チャンネルと CC 番号で判定します。複数の有効なポートで同じチャンネル・CC を送ると同じ割り当てが動きます。CC 0–119 の 7ビット絶対値を全範囲に割り当てます。相対エンコーダーや14ビットCCには未対応です。更新はメッセージスレッドでまとめて行い、サンプル単位ではありません。値の平滑化はプラグインに依存します。Esc、プリセット切替、チェーン変更で学習をキャンセルします。旧版からの読み込みはできますが、新しい割り当てを含む XML は旧版で読めません。

## 0.3.1: ライブ操作の表示

- プラグイン編集ウィンドウの上部に **Emergency mute** を追加しました。プラグインが Esc を受け取る場合も、ボタンを使ってミュートできます。
- **Audio + MIDI** を開いている間は出力を有効化できません。閉じた後に **Enable** を押してください。
- 現在のチェーンと切替待ちを表示し、サンプルレートとバッファを独立表示します。プリセットの保存先は左側の **Save to** に表示します。
- MIDI Learn の待ち状態と最後のチャンネル／CCを対象エフェクト行で確認できます。

## 0.4.0: VST間のルーティング

- **Signal map** を押すと、入力から出力までの接続を上から下にたどれます。各行の「#1 > #3」はラックの1番から3番への接続です。並列の枝は **MIX** で合流し、**OUT** に送られます。**FX rack** で編集画面に戻ります。
  - **接続・分岐**　INPUT または VST の行から送り先の行へドラッグします。緑枠の候補にドロップすると、送り先の入力元が切り替わります。同じ送り元から別の行にも接続できます。循環を防ぐため、VST 間ではラック番号の小さい側から大きい側にだけ接続できます。
  - **切断**　接続線の矢印を右クリックし、番号を確認して **Disconnect** を選びます。送り先はホスト入力に戻り、原音が入ります。ホスト入力自体は切断できません。
  - **設定**　VST の行をクリックすると **Bypass**、**Channel mode**、入力元、送り先を変更できます。並列の終点では **Return level** も調整できます。変更を残すには **Save** を押します。
- **Route → Input from** で、直前、ホスト入力、または上にあるVSTを選択します。各VSTの入力元は1つです。
- **Input sends** または **Route → Output sends** で、同じ入力やVST出力を複数のVSTに送れます。送り先を追加すると、そのVSTの入力元は切り替わります。VSTの送信を解除した送り先はホスト入力に戻ります。
- **Channel mode** で通常のステレオ、Lだけ、Rだけ、VSTに入れる前に左右入替を選べます。L/R片側モードでは、選んだ入力をVSTに渡して同じ側に戻し、反対側はそのVSTを通りません。左右を別VSTで処理して別々のチャンネルに残すときは、L onlyの次にR onlyを直列に置きます。
- 送り先のない各枝の出力を、同じ比率でステレオに混ぜます。各枝の終点で **Route → Return level** を調整できます。補正をオフにすると遅延は揃えません。レイテンシー表示は最長経路の報告値を使います。プラグインの遅延が枝ごとに違うと位相がずれることがあります。
- **Save** で設定を保存します。旧XMLは従来の直列で読み込みます。ルーティングを含む新XMLは旧版では開けません。

## 0.4.1: 複数のVST編集ウィンドウ

**Edit** でエフェクトごとのウィンドウを同時に開けます。同じ行をもう一度押すと既存のウィンドウを手前に出します。ウィンドウを閉じてもエフェクトは動作を続けます。別のプリセットやチェーンに切り替えると、古いエフェクトを誤って編集しないよう以前のウィンドウは閉じます。

## 0.4.2: ライブ画面の改善

機器設定を開くとミュートされます。未準備のプリセットに切り替えようとしても現在の音は変わらず、その理由を表示します。ルーティングの送り先には現在の入力元を表示し、MIDI Learnに必要な入力設定を最初に案内します。

## 0.4.3: ライブ信頼性の修正

- 自動復帰を有効にした場合、同じ機器・設定に戻っても入出力がまだ使えなければ待機します。Esc は復帰を取り消します。ドライバーが再起動イベントを送らない場合は、手動で機器を開き直してください。
- MIDIでは最後に届いたPCを基準に、それ以前のCCを破棄し、PC直後に届いたCCを選択先に適用します。同じCCは最新値を使います。
- エフェクト削除時は、明示した入力と「直前」の指定のどちらでも、削除したエフェクトの入力元を引き継ぎます。

## 0.6.0: Live Guitar Host、VST2／VST3、個別ゲイン

各エフェクトの **IN / OUT dB** ボタンから独立に −60〜+12 dB を設定できます。INはVSTの直前、OUTは直後（並列ルートのReturn levelより前）です。メーターはそれぞれのゲイン適用後を表示し、片側ルーティングでは反対側を調整しません。バイパス中は両ゲインを適用しません。ダブルクリックで0 dBに戻り、設定はプリセットに保存されます。旧プリセットは0 dBのままです。ゲインや編集画面の選択を保存したXML（形式5）を読み込むには、この機能を含むビルドが必要です。配布済みの0.5.3では読み込めません。音声をバッファせず5 msのゲインランプでクリックを抑えます。

**Edit** の上部で、VST純正UIとパラメータ一覧をエフェクトごとに切り替えられます。VSTを読み直さず、音やパラメータ値は変わりません。選択はプリセットに保存できます。純正UIを持たないVSTは一覧のみです。

## 0.5.2: 切替失敗時の復帰とエフェクトごとのIN／OUT

プリセット切替中、切替先のVSTが処理停止・チャンネル構成異常・例外・NaN／∞を返した場合、異常ブロックを出力せず元のプリセットを継続します。無音は正常な設定でも起こるため異常判定しません。VSTが応答しない場合やホストごとクラッシュする場合は対象外です。

各エフェクトの行に入力・出力ピークを表示します。ステレオは大きい側、片側処理は選んだ側を表示し、バイパス中は素通し信号を両方に表示します。OUTは並列リターンのレベル調整・合流前です。画面下の **FX meters** を外すとメーターの計測も止まり、行が縮みます。音声バッファや遅延は変わりません。

## 0.5.1: 並列リターンの音量

並列ルートの終点の **Route → Return level** で −60〜+12 dB を調整します。スライダーのダブルクリックで 0 dB に戻ります。合流時の平均化は従来どおりで、0 dB なら旧版と同じ音量です。上げすぎると出力がクリップするため、メーターを確認してください。調整は5 msで滑らかに反映され、バッファや音の遅延は増えません。単一路では適用されません。通常のプリセット保存でレベルも記録され、変更を含むXMLは0.5.1以降で開けます。

## 0.5.0: 並列経路の遅延補正（PDC）

**PDC: Off** を押すと有効になります。初期値はオフで、オン／オフはプリセットに保存できます。枝が複数あるとき、各VSTが報告する処理遅延を使って終点と片側処理の素通し側を揃えます。短い経路は最長経路まで待ちます。VSTの意図したディレイや残響、別プリセット同士の時間差は補正しません。

VSTの報告値が動作中に変わると補正は一時停止し、無補正で再生を続けます。**PDC: Paused** メニューから再準備またはオフにできます。補正用メモリは1チェーン1 MiB／準備済みチェーン全体16 MiBまでです。制限を超えるプリセットは読み込まず、現在のチェーンを維持します。PDCを含むXMLは旧版では開けません。

### Windows exclusive input
Keep the same input and output interface and use a sample rate supported by both
endpoints when opening them together. Some USB interfaces report mono capture
as supported but reject initialization. In exclusive mode the host retries that
format failure with the input endpoint's native channel layout; only the
requested logical input channels are passed to the engine. This does not turn
on both guitar inputs, switch drivers/share mode, or alter the system format.
A device in use, a disabled exclusive mode, or denied microphone access must
still be resolved outside this fallback.

For a test build on an idle Windows capture device, run
`"Live Guitar Host.exe" --exclusive-input-check "<exact input device name>"`.
This checks the input dropdown with no output or persistent configuration and
returns zero only when one logical input is active in exclusive mode. Optionally
append the exact sample rate and buffer size, e.g. `96000 288`. It is
deliberately not part of unattended CTest.

## 0.6.2: リアルタイム処理の最適化

各VST出力の異常値検査をSSE2で高速化。NaN/Inf発生時の安全な消音と正常復帰は従来通り。音色、既存設定、ルーティング、遅延補正は変更しない。
48kHz/128サンプルのオフライン測定では、8段の軽量パススルーでメーターOFF 9.31→3.06 µs、ON 10.22→4.35 µs（6組の交互測定）。実機往復遅延・重いVST自体の処理時間とは異なる。詳細は [PERF-VALIDATION.md](PERF-VALIDATION.md)。

### Native VST editor window sizing

Resizable plug-in editors can now use the Windows native maximize/restore
button and normal native resize borders. The host waits for the VST editor
attachment negotiation instead of treating a temporary 10×10 VST wrapper as
its preferred size. Minimum limits include the host toolbar and native window
frame. Fixed-size editors are not enlarged; individual plug-ins may cap the
editor size inside a larger maximized host window. Switching to the parameter
list and back retains the previous native editor size when available. Closing
and reopening the same editor instance retains its window.

Validation: Harmonic Designer 0.5.4 in the host, isolated Windows desktop,
100% DPI, 2048×1104 work area. Old initial client 285×91 clipped a 460×340
view; new initial client 1150×794 contains 1150×760 view and 34-pixel toolbar.
Minimum 460×374, native maximize/restore, multiple windows, parameter-list
switch, generic-first native attachment, and close/reopen verified. Manual
Windows Snap gestures, multiple monitor DPI changes, actual audio hardware
and cross-session window-size persistence were not tested.
