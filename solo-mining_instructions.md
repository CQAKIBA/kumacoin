# KumaCoin ソロマイニング手順

Windows PC上で動作するKumaCoinウォレットにマイナーを直接接続し、ソロマイニングする手順です。

## 1. KumaCoinウォレットのRPCサーバーを設定する

エクスプローラーのアドレスバーに `%APPDATA%\Kumacoin` と入力し、以下の設定ファイルをメモ帳などで開きます。

```text
C:\Users\UserName\AppData\Roaming\Kumacoin\kumacoin.conf
```

`kumacoin.conf` が存在しない場合は新規作成し、以下の内容を記述します。すでに設定がある場合は、既存の設定を残しつつ該当項目を変更します。

```ini
server=1
rpcport=7585
rpcuser=omaekuma
rpcpassword=123456
```

- `server`：RPCサーバーを有効にします。
- `rpcport`：RPCサーバーのポート番号です。KumaCoinのメインネットでの標準値は `7585` です。
- `rpcuser`：RPC接続用のユーザー名です。
- `rpcpassword`：RPC接続用のパスワードです。例のまま使用せず、英数字で構成した十分に長い独自のランダムなパスワードに変更してください。

ポート番号、ユーザー名、パスワードは適宜変更できます。

同じPCからのみRPC接続する場合、`rpcallowip` の指定は不要です。KumaCoinでは、この項目を指定しなければループバックインターフェースのみでRPC接続を待ち受けます。意図しない `rpcallowip` 設定がある場合は削除もしくは#でコメントアウトしてください。RPCポートを不用意に外部に公開すると危険です。

設定ファイルを保存したら、ウォレットを完全に終了してから再起動し、他のノードへの接続とブロックチェーンの同期が完了するまで待ちます。

> メモ帳で新規作成する場合は、ファイル名が `kumacoin.conf.txt` にならないように注意してください。

## 2. マイナーをダウンロードする

以下の公式GitHubリポジトリのReleasesページから、Windows向けのcpuminer-optをダウンロードして解凍します。

- [cpuminer-opt — Releases](https://github.com/JayDDee/cpuminer-opt/releases)
- [cpuminer-opt — GitHubリポジトリ](https://github.com/JayDDee/cpuminer-opt)

本手順では、64ビット版Windowsと、汎用的なSSE2対応版の `cpuminer-sse2.exe` で1スレッドで起動します。実行環境のCPUがわかっている場合は、より高速なCPU命令の実行ファイルも利用できます。

## 3. マイニング用のバッチファイルを作成する

解凍した `cpuminer-sse2.exe` と同じフォルダに `kuma.bat` を作成します。

メモ帳などで以下の内容を記述し、保存してください。

```bat
cpuminer-sse2.exe --threads=1 -a quark -o http://127.0.0.1:7585 -u omaekuma -p 123456 --no-stratum --no-gbt
pause
```

ポート番号、ユーザー名、パスワードは、手順1で設定したRPCサーバーの設定と一致させてください。

- `--threads=1`：PCのリソースを占有しすぎないようにスレッド数を設定します。
- `-a quark`：KumaCoinの採掘アルゴリズムであるQuarkを指定します。
- `-o`：RPCサーバーの接続先を指定します。
- `-u` / `-p`：RPC接続用のユーザー名とパスワードを指定します。
- `--no-stratum`：Stratum接続を無効にします。
- `--no-gbt`：従来のgetwork方式で採掘します。

## 4. ソロマイニングを開始する

KumaCoinウォレットを起動した状態で `kuma.bat` をダブルクリックします。

RPC接続が成功し、ハッシュレートが表示されれば、マイニングが開始されています。採掘に成功し、ブロックがネットワークに承認されると、報酬は接続先のKumaCoinウォレットに入ります。getwork方式では報酬受取アドレスを別途指定する必要はありません。

暗号化したウォレットでは、採掘したブロックに署名できるよう、必要な間はロックを解除してください。マイニング終了後は再びロックしてください。

マイニングを停止するには、マイニングソフトのウィンドウで `Ctrl+C` を押すか、ウィンドウを閉じます。

> CPUの負荷が高くなるため、冷却には注意してください。特に、小型PCやノートPCで長時間実行すると故障する場合があります。
