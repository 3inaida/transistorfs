# transistorfs

Учебная виртуальная файловая система (Linux kernel module), моделирующая транзисторы.

## Что реализовано

- ФС монтируется пустой, но с файлом `README` внутри ФС.
- `README` доступен только на чтение, изменять содержимое и права нельзя.
- В коде зашиты модели: `2N2222`, `BC547`, `KT315`, `BD139`.
- Можно создавать только файлы вида `MODEL` или `MODEL-N`, где `N` в диапазоне `1..2^31-1`.
- После записи в файл выполняется валидация строки `Uc Ic Ub Ib`.
- Если строка валидна и укладывается в пределы модели, создаётся/обновляется `MODEL(.state or -N.state)` с током эмиттера `Ie = Ic + Ib`.
- Если строка невалидна, файл `.state` удаляется.
- Файлы `.state` только для чтения.

## Сборка

```bash
make
```

## Загрузка и монтирование

```bash
sudo insmod src/transistorfs.ko
sudo mkdir -p /mnt/tfs
sudo mount -t transistorfs none /mnt/tfs
```

## Пример

```bash
cd /mnt/tfs
ls
# README

echo "5 0.01 0.7 0.0001" > BC547
cat BC547.state
```

## Размонтирование

```bash
sudo umount /mnt/tfs
sudo rmmod transistorfs
```
