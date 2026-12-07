# zdp

- `diskimg/`: программа для работы с образами дисков.
- `bootloader/`: загрузчик ОС для MBR и программа настройки `bootcfg`.

## Требования

`gcc`, `make`, `nasm`, `python3`, для запуска загрузчика `qemu-system-x86_64`.

```sh
sudo apt install build-essential nasm python3 qemu-system-x86
```

## Сборка

```sh
make -C diskimg        # diskimg/build/diskimg
make -C bootloader     # bootloader/build/stage1.bin, bootloader/build/stage2.bin
```

## diskimg

```sh
diskimg create IMAGE --fs fat12|fat16|fat32|ntfs|iso9660 [--size SIZE] [--container raw|vhd-fixed|vhd-dynamic] [--label L] [--from DIR]
diskimg info    IMAGE
diskimg ls      IMAGE [PATH] [-l] [-r]
diskimg cat     IMAGE PATH
diskimg extract IMAGE [PATH...] -o DIR
diskimg add     IMAGE SRC... [-d DEST]
diskimg rm      IMAGE PATH... [-r]
diskimg mkdir   IMAGE PATH [-p]
```

Раздел диска выбирается опцией `-p N` (для `mkdir`: `--part N`).

Примеры:

```sh
diskimg create floppy.img --fs fat12 --size 1.44M
diskimg add floppy.img file.txt
diskimg ls -l floppy.img

diskimg create disk.vhd --fs ntfs --size 64M --container vhd-dynamic --from ./files
diskimg extract disk.vhd -o ./out

diskimg create cd.iso --fs iso9660 --from ./files
```

## bootloader

Команды выполняются из каталога `bootloader/` после сборки.

```sh
python3 tools/bootcfg.py install      disk.img          # установить загрузчик
python3 tools/bootcfg.py set-password disk.img          # задать пароль
python3 tools/bootcfg.py name         disk.img 1 "FreeDOS"
python3 tools/bootcfg.py set          disk.img --timeout 10 --default 1 --game-seconds 60 --attempts 3 --lockout 30
python3 tools/bootcfg.py status       disk.img
python3 tools/bootcfg.py uninstall    disk.img          # вернуть исходный MBR
```

Запуск в QEMU:

```sh
qemu-system-x86_64 -enable-kvm -m 512 -drive file=disk.img,format=raw -audio none
```
