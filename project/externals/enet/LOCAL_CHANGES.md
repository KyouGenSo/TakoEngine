# ENet へのローカル修正

取り込んだ版は、master の `5aa1b688acc939f315307eb5e59df109638dbcdd`（1.3.18 の後の修正を含む。https://github.com/lsalzman/enet）。
写したのは、`callbacks.c`・`compress.c`・`host.c`・`list.c`・`packet.c`・`peer.c`・`protocol.c`・`win32.c`・`include/`・`LICENSE` だけ（`unix.c` とビルドのファイルは入れていない）。

ライブラリを差し替えるときは、下の修正を入れ直す。修正した所には `[TakoEngine]` で始まるコメントを付ける。

## ソースの修正

無し。

## ソース以外の違い

- 自分の .vcxproj は無く、`TakoEngine.vcxproj` が .c を直接ビルドする。警告は出さない設定にしてある
