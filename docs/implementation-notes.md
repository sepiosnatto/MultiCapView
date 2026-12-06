# 実装メモ（内部の作り）

README から移した、内部実装の詳細メモです。動作の仕組み・スレッド構成・DirectShow / WASAPI の扱いなど、コードを読むときの手がかりをまとめています。


- **デバイスの共有**: 描画とキャプチャは同じ `ID3D11Device`（`D3D11_CREATE_DEVICE_BGRA_SUPPORT`）を使います。
  WinRT 側へは `CreateDirect3D11DeviceFromDXGIDevice` で橋渡ししています。
- **スレッド**: `Direct3D11CaptureFramePool::CreateFreeThreaded` を使うため、フレームは専用スレッドに届きます。
  フレーム（`Direct3D11CaptureFrame`）は mutex で受け渡し、描画スレッドで自前のテクスチャへ
  `CopySubresourceRegion` してから `Close()` します。D3D11 のイミディエイトコンテキストは描画スレッドのみが触ります。
  キャプチャ側スレッドも同じデバイスに触るため、デバイス作成直後に
  `ID3D11Multithread::SetMultithreadProtected(TRUE)` を有効にしています。
- **ソースのリサイズ**: フレームプールのサーフェスは作ったときのサイズ固定なので、
  `ContentSize` がプールのサイズと変わったら `Direct3D11CaptureFramePool::Recreate` で作り直します。
  **`Recreate` は GraphicsCapture のコールバックスレッドから呼ぶと失敗する**ため、
  `FrameArrived` では「作り直しの依頼」を立てるだけにし、実際の `Recreate` は
  プールを作ったのと同じ描画スレッド（`AcquireLatest` の末尾）で実行します。失敗したときは
  バックオフしながら再試行し、その間も届いたフレームの `ContentSize` ぶんだけをコピーして表示を続けます
  （映像が消えてプレースホルダーのまま固まらない）。
- **メニュー操作中・ウィンドウの移動 / サイズ変更中の描画**: メニューバーを開いている間やウィンドウをドラッグしている間は、
  `DispatchMessageW` の内側のモーダルループに入って `Run()` のメインループが止まるため、そのままだと映像が固まります。
  `WM_ENTERMENULOOP` / `WM_ENTERSIZEMOVE` で 16ms の `SetTimer`（ID 1）を始め、`WM_TIMER` で 1 フレーム分の
  `Render()` を回します（移動中は `WM_SIZE` が来ないので、タイマー側でもクライアントサイズに合わせて
  `Renderer::Resize` を呼びます。変わっていなければ何もしません）。`WM_EXITMENULOOP` / `WM_EXITSIZEMOVE` で
  両方のモーダル状態が解除されたら `KillTimer` します（ENTER / EXIT は入れ子になることがあるので深さで数えます）。
  リサイズ中は `WM_SIZE` からも `Render()` が呼ばれるので、タイマーの前回の呼び出し以降に描いていたら
  その回のタイマーは見送ります（`Present(1)` が 2 回続いてドラッグが重くならないように）。
  `Render()` はフレームの途中で `WM_SIZE` / `WM_PAINT` / `WM_TIMER` から呼ばれることがあるため、
  `m_rendering` で再入を防いでいます（`BeginFrame` / `EndFrame` を入れ子にしない）。
- **トリミング**: ソースは正規化クロップ矩形 `cropLeft, cropTop, cropRight, cropBottom`（初期値 0, 0, 1, 1）を持ち、
  描画時に頂点シェーダーの `g_uvRect` でテクスチャの UV を `lerp()` して切り出します（テクスチャのコピーや
  シェーダーの分岐は不要）。枠に収めるときのアスペクト比は
  `元のアスペクト比 * (cropW / cropH)`（クロップ後の実効アスペクト比）を使います。
  `Alt` + ドラッグ中は掴んだ辺の移動量を「映像が映っている矩形（letterbox を除いたフィット矩形）」の
  変化として扱い、同じ比率でクロップ値を更新するので、残った部分が拡大・縮小しません。
- **音声**: ソースごとに 1 本のキャプチャスレッド（MTA）を立て、
  `ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, ...)` でプロセスツリーの音声だけを取り出します。
  この仮想デバイスにはミックスフォーマットが無いので、`GetMixFormat` は使わずに
  こちらの形式（16bit PCM / 出力デバイスと同じチャンネル数・サンプリング周波数）を指定し、
  `AUDCLNT_STREAMFLAGS_LOOPBACK | EVENTCALLBACK | AUTOCONVERTPCM | SRC_DEFAULT_QUALITY` で開きます
  （エンジン側がレート・チャンネルを変換してくれる）。取得したパケットは float にしてリングバッファへ積み、
  ミックススレッド（1 本、MMCSS "Audio"）が既定の出力デバイス（共有モード、ミックスフォーマットそのまま）へ
  加算ミックス + `std::clamp` のソフトクリップで書き込みます。
  同じプロセス ID のウィンドウが複数あってもキャプチャは 1 本を共有（参照カウント）し、
  最後の 1 つが OFF になったらスレッドと COM オブジェクトを停止・解放します。
- **ソースごとの音量**: キャプチャ（`ProcessCapture` / `InputCapture` / 映像と同じグラフの `ExternalSource`）が
  `std::atomic<float>` のゲイン（`0.0`〜`1.0`）を持ち、ミックススレッドがリングから加算するときに
  `MixInto(..., gain)` でサンプルへ掛けます。ゲインの読み取りは毎バッファなので、スライダーを動かすと
  次の出力バッファから音量が変わります（グラフの組み直しやキャプチャの再起動はしません）。
  右クリックメニューの `ボリューム...` は、キャンバス内の Dear ImGui パネル（スライダーと `閉じる` ボタン）で、
  スライダーが変わるたび（ドラッグの途中も含む）に `App::SourceItem::audioVolume` と `AudioMixer` を更新し、
  パネルを閉じても値は `audioVolume` に残るので、音声の ON / OFF や音声デバイスの選び直しをしても同じ音量で鳴ります。
- **ソースプロパティ（`SourcePropertiesWindow`）**: キャンバス内の Dear ImGui パネルに、ラジオ（種別）・
  コンボ（取り込み対象 / 音声入力デバイス）・チェックボックスを置きます。開いている間は入力のゲートで
  裏のキャンバス操作を止め、`Tab` / `Enter` / `Esc` は ImGui 側でダイアログと同じように扱います。
  適用時は「取り込み元が変わったか」を `TargetWindow()` / `DevicePath()` で比べ、変わっていなければ
  キャプチャを開き直さず音声の設定だけを反映します（映像が一瞬止まらない）。変わったときは新しいキャプチャを
  先に開いてから差し替え、失敗したときは元のソースをそのまま残します。
- **マウスカーソルの表示**: `GraphicsCaptureSession::IsCursorCaptureEnabled` を `CaptureSource` が
  `std::atomic<bool>` で持ち、開始時の `Start` / `StartMonitor` に `showCursor` として渡します。
  実行中の切り替え（`SetCursorVisible`）は、セッションのプロパティをその場で書き換えるだけなので、
  キャプチャを開き直さずに次のフレームから反映されます。`IsCursorCaptureEnabled` を持たない古い OS や、
  呼び出しで例外が出る環境では、`ApiInformation::IsPropertyPresent` と `try/catch` で黙って諦めます
  （カーソルを映せないだけで、キャプチャはそのまま動きます）。既定は非表示（従来と同じ）。
- **全画面（`F11`）**: `WINDOWPLACEMENT` と `GWL_STYLE`、`GetMenu()` のメニューハンドルを覚えて
  `WS_POPUP` ＋ モニターの `rcMonitor` に `SetWindowPos`。戻すときはスタイル・メニュー・
  `SetWindowPlacement` を復元して `DrawMenuBar`。
- **吸着（スナップ）**: ドラッグ中の矩形の四辺と、キャンバスの四辺（0 / 1）・他のソースの四辺（`x`, `x+w` など）を
  正規化座標で比べ、`10px * DPI / 96` 以内なら一番近い線へずらします。移動は左右（上下）どちらかの辺、
  リサイズは掴んでいる辺だけを吸着させ、吸着後に「24px は内側に残す」クランプをかけます。
  `Shift` を押している間は吸着をスキップします。
- **キャンバスに合わせる**: `FitInside(クライアント全体, 実効アスペクト比)` の正規化値を入れ、
  広げる前の `x / y / w / h` を `restoreX…` に覚えておいてトグルで戻します。
  ウィンドウのリサイズ時（`OnSize`）は、広げているソースを広げ直します。
- **切り分け**: フレームが届かない／コピーできないときは、`OutputDebugStringW`（VS の「出力」ウィンドウ）に
  受信数・`Recreate` の HRESULT・サイズの不一致などを簡潔に出します。音声も
  `[MCV/audio]` の接頭辞で、出力フォーマット・キャプチャの開始 / 終了・失敗理由（HRESULT つき）を出します。
- **描画**: 4 頂点の TriangleStrip を `SV_VertexID` から生成し、矩形と UV 矩形を NDC と正規化 UV の
  定数バッファ（32 バイト）で渡します。テクスチャ用と単色（枠・プレースホルダー・インジケータ）用の
  2 つのピクセルシェーダーを実行時に `D3DCompile` しています。
- **スケーリングの補間モード**: ニアレスト / バイリニアはサンプラーのフィルタ
  （`POINT` / `LINEAR`）だけで切り替え、バイキュービック / ランツォシュ-3 / NIS 風は
  ピクセルシェーダーで実装しています（モードごとに PS とサンプラーを束縛し直すだけなので、
  描画先やテクスチャのコピーは増えません）。シェーダー内では `g_texture.GetDimensions()` で
  テクセルサイズ `1 / float2(w, h)` を取り、`uv * size - 0.5` でテクセル中心が整数になる座標に
  直してから、整数オフセットのタップを重み付きで合成します（重みは必ず合計で正規化し、
  負の重みによるオーバーシュートは最後の `saturate` で抑える）。トリミング中は
  `clamp(sampleUv, g_uvRect.xy + 0.5 * texel, g_uvRect.zw - 0.5 * texel)` で
  クロップ外のテクセルを拾わないようにしています。NIS 風は補間した色に、輝度の方向性勾配で
  重み付けした十字 4 近傍の差分を足し、近傍の最小 / 最大へクランプしてリンギングを防ぎます。
  これらのシェーダーがコンパイルできない環境でもアプリは起動し、そのモードはバイリニアで描画します。
- **描画ペース**: `Present(1, 0)`（VSync 待ち）でフレームレートを整え、メッセージループは `PeekMessage` で回します。
  最小化・オクルード時は `Sleep` して CPU を使いません。
- **キャプチャデバイス（映像）**: 列挙は `ICreateDevEnum::CreateClassEnumerator(CLSID_VideoInputDeviceCategory, ...)`
  で moniker を回し、`IPropertyBag` から `FriendlyName` / `DevicePath` を読みます（`DevicePath` が開くときの ID）。
  `qedit.h` は Windows 10/11 SDK に無いため、`ISampleGrabber` / `ISampleGrabberCB` と
  `CLSID_SampleGrabber` / `CLSID_NullRenderer` / `IID_ISampleGrabber` / `IID_ISampleGrabberCB` は
  `src/DirectShowCommon.h` に自前定義しています（vtable の順序・引数の型・`STDMETHODCALLTYPE` は qedit.h と同一）。
  グラフは `IGraphBuilder` + `ICaptureGraphBuilder2` で、キャプチャピンの `IAMStreamConfig` から
  1920x1080 以下の候補を「解像度 → 圧縮形式を 0.7 倍で評価した実効 FPS → 非圧縮優先」で選んで `SetFormat` します。
  そのあと **デバイス → SampleGrabber（RGB32 を要求）→ NullRenderer** を `RenderStream` でつなぎます
  （必要なら Color Space Converter や MJPEG デコーダが入る。`RenderStream` が通らないときは
  手動で `Connect` し、直結できなければ Color Space Converter を挟む）。
  グラフ構築後に `IMediaFilter::SetSyncSource(nullptr)` で**リファレンスクロックを外し**、
  `SetBufferSamples(FALSE)` + `SetOneShot(FALSE)` + `SetCallback(cb, 1)` で `BufferCB` に直接フレームを受け取ります。
  `biHeight` が正（ボトムアップ）のときは、行を逆順に詰め直してから D3D11 テクスチャへ渡します。
  バッファは `m_writeBuffer`（ストリーミングスレッド専用）/ `m_readyBuffer`（mutex 保護の最新）/ `m_renderBuffer`（描画スレッド専用）
  の 3 枚を shared_ptr で持ち、書き込み完了時に mutex の中で `std::swap(m_writeBuffer, m_readyBuffer)` するだけ。
  描画スレッドも同様にポインタを入れ替え、重い `UpdateSubresource` はロックの外で行います
  （ロックを持つ時間とメモリコピーを最小化）。
  グラフの構築・Run・後始末は専用スレッド（COM は MTA）で行い、停止はイベントでそのスレッドに伝えて join します
  （`IMediaControl::Stop` はグラフのスレッドが止まるまで待つので、UI を固めません）。
  デバイスが外れたら `IMediaEvent` の `EC_DEVICE_LOST` でソースを閉じます。
  デバイスは `TargetWindow()` が `nullptr`、`ProcessId()` が `0` を返すので、
  閉じられた判定とプロセスループバック音声は自動的にスキップされます。
- **キャプチャデバイスの音声（録音デバイス）**: 一覧は DirectShow の `CLSID_AudioInputDeviceCategory`
  で列挙します（AmarecTV と同じ並び）。取り込みも
  **デバイス → SampleGrabber（16bit PCM）→ NullRenderer** のグラフで、リファレンスクロックは既定（システムクロック）のまま使います。
  `SetSyncSource(nullptr)` でクロックを外すと、録音デバイスによってはサンプルの送出が止まり `(受信 0.0 KB)` になるためです
  （映像側は従来どおりクロックを外しています）。接続前には `IAMBufferNegotiation::SuggestAllocatorProperties` で
  20ms 程度のバッファ（最低 1024 バイト）を提案し、既定の 500ms 級バッファによる遅れを防ぎます。
  キャプチャピンの `IAMStreamConfig` から 16bit PCM の候補（出力と同じレート・チャンネルを優先）を選んで `SetFormat` し、
  つながらないデバイスでは形式指定を外して受け取り、**こちら側でチャンネル数（モノラルは複製）と
  サンプリング周波数（線形補間）を出力フォーマットへ変換**してからリングへ積みます。
  16bit PCM 以外（float32 / 8bit / 32bit PCM）も受け取れるようにしてあり、
  対応できない形式は理由をダイアログで伝えます。
  `AudioMixer` は「プロセスルックバック（PID）」と「録音デバイス（`DevicePath`）」を
  `SourceRef` で区別して同じ ID 空間で管理し、1 つのミックス出力へ加算するので、
  ゲーム機の音とウィンドウの音を同時に鳴らせます（同じ PID / 同じデバイスは 1 本を共有）。
- **映像と同じグラフへの同居（`AudioGraphTap`）**: 映像キャプチャデバイスのソースに録音デバイスを紐づけると、
  `VideoDeviceSource::StartWithAudio` が映像の `IGraphBuilder` を組み立てる途中で `AudioGraphTap::Attach` を呼び、
  同じグラフに `録音デバイス → SampleGrabber(PCM) → NullRenderer` を追加します。
  グラフは 1 つなので、`IMediaControl::Run()` 1 回で映像と音声が同時に動き出します（AmarecTV と同じ）。
  タップの中身は単独の録音デバイス（`AudioMixer.cpp` の `InputCapture`）の同居モードを共用していて、
  デバイスの開き方・入力ミックスの有効化・96000 Hz 優先の形式選び・フロー制御のログはそのまま使えます。
  受け取った PCM はコールバックで `AudioMixer::PushExternalAudio` へ渡し、`AudioMixer` 側で
  チャンネル数・レートをミックス出力に合わせて変換します（変換の本体は `ConvertPcmToFloatRing` に共通化）。
  同居中はクロックを外さず、終了時は `AudioGraphTap::Detach`（`SetCallback(nullptr)`）→ `IMediaControl::Stop()` の順で止めます。
  音声 ON / OFF は `AudioMixer::SetExternalSourceMuted` で、ミックスに加えるかどうかだけを切り替えます
  （グラフを組み直さないので映像が途切れません）。
  同居に失敗したとき（他のアプリが録音デバイスを使用中など）は映像だけで続け、
  音声を ON にしたときに従来の別グラフ方式へ自動でフォールバックします。
- **画面全体（モニター）のキャプチャ**: `CaptureSource` に `StartMonitor(HMONITOR)` を追加し、
  `IGraphicsCaptureItemInterop::CreateForMonitor` で作った `GraphicsCaptureItem` を
  ウィンドウのときと同じ `BeginCaptureItem()`（フレームプール・`FrameArrived`・`Recreate`）に渡します。
  `TargetWindow()` は nullptr を返すので、ウィンドウが閉じたかどうかの判定（待機への切り替え）の対象にはなりません。
- **字幕のテクスチャ**: `TextSource` が DirectWrite で測ったレイアウトから、縁取り分を含むテクスチャサイズを決め、
  `D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE` の `B8G8R8A8_UNORM` に Direct2D の
  `ID2D1DeviceContext`（`CreateBitmapFromDxgiSurface`、`D2D1_ALPHA_MODE_PREMULTIPLIED`）で描きます。
  グリフの輪郭は `IDWriteTextRenderer` の自作実装で `GetGlyphRunOutline` → `ID2D1TransformedGeometry` →
  `DrawGeometry`（縁取り、線の太さは設定の 2 倍で外側に設定分だけ出る）→ `FillGeometry`（文字本体）の順です。
  描き直しは文字や設定が変わったときだけ（`UpdateSettings`）行います。
- **字幕の合成**: 字幕のテクスチャはプリマルチプライドなので、`Renderer::DrawTextureAlpha` が
  `ONE / INV_SRC_ALPHA` のブレンドに切り替えて描きます。アルファを保つシェーダー（`PSTextureAlpha`）と
  バイリニアを使い、透明部分が黒ずまないようにしています。

- **二重音防止（アプリごとの出力先の退避）**: `AudioRoute` が、音声を ON にしているウィンドウの
  アプリの「既定の出力先」を、指定した仮想デバイス（VB-Cable の `CABLE Input` など）へ切り替えます。
  プロセスループバックは出力先に依存せずに取れるので、MCV からは 1 つだけ鳴ります。
  - 使う API: 非公開の WinRT クラス `Windows.Media.Internal.AudioPolicyConfig` の
    `IAudioPolicyConfigFactory`（音量ミキサーのアプリごとの出力先と同じもの）。
    `CoCreateInstance` ではなく `RoGetActivationFactory` で取得します。
  - IID は OS で 2 種類あり、ビルド番号で選びます（`RtlGetVersion` の `dwBuildNumber`）。
    Windows 11 / Windows 10 21H2 以降（22000 以上）は `{ab3d4648-e242-459f-b02f-541c70306324}`、
    それ以前（17134 以上）は `{2a59116d-6c4f-45e0-a74f-707e3fef9258}`。
    Microsoft が OS の途中で IID を変えたためで、vtable の並びはどちらも同じです。
  - vtable は `IUnknown`(3) → `IInspectable`(3) → 内部メソッド 19 → `SetPersistedDefaultAudioEndpoint`
    （25 番目）/ `GetPersistedDefaultAudioEndpoint`（26 番目）/ `ClearAllPersistedApplicationDefaultEndpoints`（27 番目）。
    使わない 19 個も必ず宣言します（省くと別のメソッドを呼んでしまいます）。
  - デバイス ID は `IMMDevice::GetId` の値を `\?\SWD#MMDEVAPI#{device-id}#{e6327cad-dcec-4949-ae8a-991e976a79d2}`
    の形に包んで渡し、読み出したときは外します。空 / NULL は「システム既定」。
    役割（`eConsole` / `eMultimedia`）の両方に同じ値を入れ、元に戻すときも両方戻します。
  - 安全策: 既知のビルド範囲だけを使い、取得できたオブジェクトのランタイムクラス名と `GetIids` の一覧を
    確かめてから使います。未公開関数の呼び出しは `__try / __except`（SEH）で包み、vtable がずれて
    アクセス違反になってもアプリを落とさず、`[MCV/audio]` にログを出して機能だけ止めます。
    音声セッションがまだ無いアプリでは `E_INVALIDARG`（0x80070057）が返りますが、失敗扱いにしません。
  - 元に戻す責任: アプリごとの出力先は Windows が覚えるので、音声 OFF・ソース削除・すべてクリア・終了で
    必ず戻します（参照カウントで、同じアプリのウィンドウが複数あっても最後の 1 つで戻す）。
    落ちてしまった場合に備えて、逃がす前に「exe のパス + 元の出力先」を `mcv_settings.ini` の
    `[audio_route_restore]` に残し、次回起動後メニューの `退避中の出力先をすべて元に戻す` で戻せます
    （同じ記録があるアプリは、その記録を「元の出力先」として使うので、仮想デバイスを元の値として
    覚えてしまうこともありません）。

## レイアウトの保存・復元（`ProfileStore`）

- 保存するのは「キャンバスに何がどう並んでいるか」と画面全体の状態だけです。ファイルは
  exe と同じフォルダーの `mcv_profiles.ini`（UTF-8、`キー=値` の行を並べた自前の形式）。
  二重音防止の設定（`mcv_settings.ini`）とは別ファイルなので、`[audio_route]` /
  `[audio_route_restore]` には触りません。
- 形式を自前の行ベースにしたのは、`GetPrivateProfileStringW` / `WritePrivateProfileStringW` が
  UTF-8 のファイルを ANSI として読む（日本語のプロファイル名や字幕が壊れる）ためです。
  プロファイル名は「値」としてだけ持つので、セクション名に使えない文字（`]` `=` など）を含む名前でも
  そのまま保存できます。値の中の改行・バックスラッシュだけを `\n` `\\` にエスケープしています。
- 保存は毎回まるごと書き直し（一時ファイル `mcv_profiles.ini.tmp` に書いてから置き換え）なので、
  途中で落ちても前のファイルは壊れません。プロファイルの削除で番号の穴も残りません。
- 保存のきっかけは終了時（`WM_CLOSE` の早い段階と `OnDestroy` の先頭。`m_sessionSaved` で 1 回だけ）。
  初期化に失敗して終わる場合は、良いレイアウトを空で上書きしないよう `m_initialized` で止めます。
- ウィンドウの位置は `WINDOWPLACEMENT` の `rcNormalPosition` と `showCmd`（最大化）で保存し、
  復元は `ShowWindow` のあと（`ApplySavedWindowGeometry`）に行います。`WM_CREATE` の時点で
  `SW_MAXIMIZE` すると、そのあとの `ShowWindow(SW_SHOWNORMAL)` で元に戻されてしまうためです。
  画面の外になっていた（モニターを外した・解像度を変えた）ときは位置だけ OS に任せます。
- 復元は「まず繋いでみる → 失敗したら待機」の順です。`TryStartSource` が種別ごとに手がかりから
  相手を探します（ウィンドウ: 実行ファイル名＋タイトル → 実行ファイル名 / デバイス: `DevicePath` →
  表示名 / モニター: `\\.\DISPLAY1` のようなデバイス名 → 並び順 → 1 台だけならそれ）。
  `HMONITOR` は再起動で変わるので保存しません。
- 復元・再接続ではダイアログを出しません（起動時に何枚も出ると邪魔になるため）。失敗は
  `[MCV/profile]` のデバッグ出力だけにして、ソースは待機状態で残します。

## 待機中のソースと自動再接続

- ソースが死んだ（`IsClosed` / 対象ウィンドウが消えた）ときは、これまでのように取り除かず、
  `MoveSourceToWaiting` で待機にします。`capture` は破棄しますが、位置・トリミング・音量と、
  種別ごとの手がかり（`SourceItem::restore*`）は残ります。鳴らしていた音声は止め、
  `waitingAudio` に覚えておいて、繋がったときに鳴らし直します（二重音防止の退避も効きます）。
- 探索は `WM_TIMER`（ID 2、1750ms）。メニュー操作中・ドラッグ中・パネルを開いている間は見送ります。
  1 回のタイマーで繋ぐのは 1 つだけにして、重い処理を続けないようにしています。
  タイマーは待機中のソースがある間だけ動きます（`UpdateWaitingTimer`）。
- 待機中は `capture` が無いので、描画はプレースホルダー＋薄い点線風の枠。ホバー中だけ ImGui の
  小さな札（`NoInputs`）で「待機中」とソース名を出します。右クリックメニューには
  `今すぐ再接続を試す` を足しています。
- `SourceItemKind` は `capture` が無いとき `restoreKind` を返すので、待機中でもソースプロパティの
  「種別」や一覧が正しく出ます。字幕は `restoreText` から設定を戻します。

## アップデート（GitHub Releases の確認・ダウンロード・自己差し替え）

- 通信は `WinHTTP`、ハッシュは `BCrypt` だけで行います（外部ライブラリなし。`winhttp.lib` / `bcrypt.lib` をリンク）。
- バージョンは `MCV_APP_VERSION`（CMake の `project(VERSION ...)` が既定値。Release ビルドでは
  `scripts/build-release.ps1` がタグ名 `v0.2.0` → `0.2.0` を `-DMCV_APP_VERSION=...` で渡す）を
  `L"" MCV_APP_VERSION` でワイド文字列にしています。比較は `major.minor.patch` の数値だけ
  （`-beta` などの後ろは無視）です。
- 確認とダウンロードはどちらも別スレッドです。状態は `AppUpdater::SharedState`（mutex + atomic）に置き、
  `App::Render()` の先頭で `PollUpdater()` が結果を拾って ImGui のパネルを出します。
  スレッドは状態を `shared_ptr` で持つので、ダウンロード中にアプリを閉じても待たずに終われます。
- 起動時の確認は失敗しても何も出しません。手動（`ヘルプ → アップデートを確認...`）のときだけ
  「最新版です」「確認できませんでした（理由）」を出します。
- ダウンロードは exe の隣の `MultiCapView.exe.new`（書き込めないときは `%TEMP%\MultiCapView-update\`）へ。
  `.sha256` を先に取り、exe を保存してから `BCrypt` で SHA-256 を計算して一致を確かめます。
  リダイレクト（`github.com` → `objects.githubusercontent.com`）は
  `WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS` で WinHTTP に追わせます。
- 差し替えは `.bat` を使わず、`MultiCapView.exe.new --apply-update <元PID> "<元exeパス>"` として自分自身を起動します。
  `wWinMain` の先頭でこの引数を見て GUI を出さずに動き、`OpenProcess(SYNCHRONIZE)` で元のプロセスの終了を待ち、
  `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)`（250ms × 40 回リトライ）で上書きしてから新しい exe を起動します。
  元のプロセスは、レイアウトの保存（`SaveSessionLayout`）と、二重音防止で逃がした出力先の復元
  （`AudioRouteController::RestoreAll`）をしてから終了します。
- 更新後の起動には `--cleanup-update <path>` が付き、残った `.sha256` を消します。通常起動時にも
  古い `MultiCapView.exe.new` / `.new.sha256` を片付けます（前回の更新が途中で失敗したときのため）。
