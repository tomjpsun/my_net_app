這個專案採用 zephyr 裏面的 samples, 使用 DM9051 驅動

* Build
在 zephyrproject 目錄下執行
```
	west build -b rpi_pico my_net_app
```

* Flash
執行 `flash.sh`
其實就是將 build 得到的 zephyr.uf2 copy 到 pico 硬碟模式下的空間
