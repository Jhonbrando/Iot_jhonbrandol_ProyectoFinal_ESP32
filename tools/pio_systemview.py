# Agrega a PlatformIO la tarea "Capturar traza SystemView" (Project Tasks > <entorno> > Custom).
# El puerto de Wokwi sale de custom_traza_puerto en platformio.ini (4000 coordinador, 4001 estacion 2).
Import("env")

puerto = env.GetProjectOption("custom_traza_puerto", "4000")
nombre = env.subst("$PIOENV")

env.AddCustomTarget(
    name="systemview",
    dependencies=None,
    actions=[f'"$PYTHONEXE" tools/capturar_systemview.py 10 rfc2217://localhost:{puerto} {nombre}'],
    title="Capturar traza SystemView",
    description=f"Graba 10 s de traza desde Wokwi (localhost:{puerto}) en la carpeta trazas/",
)
