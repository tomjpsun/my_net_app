這個專案採用 zephyr 裏面的 samples, 使用 DM9051 驅動

* Build
在 zephyrproject 目錄下執行
```
	unset ZEPHYR_BASE   # 若 workspace 位於 symlink 路徑下（如 ~/work -> /mnt/...），
	                    # activate 設定的 ZEPHYR_BASE 會讓 linker snippet 路徑錯亂
	west build -b rpi_pico my_net_app
```

* Modbus TCP client
韌體啟動後，在 USB shell 設定目標：
```
	mb target <server IPv4> [port] [unit]
```
預設 port 為 `502`、unit 為 `1`。client 每秒讀取 offset `208~213` 校準 Pico 系統時間，再以 FC16 寫入 offset `208~214`（Trigger=`1`）。

* Flash
執行 `flash.sh`
其實就是將 build 得到的 zephyr.uf2 copy 到 pico 硬碟模式下的空間
