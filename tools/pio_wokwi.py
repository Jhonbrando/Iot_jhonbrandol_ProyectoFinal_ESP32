"""
Despues de compilar, une bootloader + tabla de particiones + programa en una sola imagen
de flash (.pio/build/<entorno>/wokwi.bin) para Wokwi.

Por que: el programa ocupa mas de 1 MB y va en la particion de 3 MB de particiones.csv.
Si a Wokwi se le da solo firmware.bin, usa su propia tabla de particiones (app de 1 MB) y
el programa no cabe. Con la imagen completa, Wokwi arranca con nuestra tabla.
"""
Import("env")  # noqa: F821  (lo define PlatformIO)


def imagen_wokwi(source, target, env):
    d = env.subst("$BUILD_DIR")
    cmd = (f'"{env.subst("$OBJCOPY")}" --chip esp32 merge-bin -o "{d}/wokwi.bin" '
           f'--flash-mode dio --flash-size 4MB '
           f'0x1000 "{d}/bootloader.bin" 0x8000 "{d}/partitions.bin" 0x10000 "{d}/firmware.bin"')
    print("Wokwi: imagen completa ->", f"{d}/wokwi.bin")
    return env.Execute(cmd)


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", imagen_wokwi)  # noqa: F821
