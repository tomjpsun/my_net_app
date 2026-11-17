
# 再次讓 Pico 進入 bootloader（按住 BOOTSEL 接 USB）
# 自動掛載 /run/media/tom/RPI-RP2/
# 複製 uf2
sudo cp ~/work/support/zephyrproject/build/zephyr/zephyr.uf2  /run/media/tom/RPI-RP2/

# 同步後 Pico 會自動重啟
sudo sync
