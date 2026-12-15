/* Prueba en el PC del re-entrenamiento del coordinador (el MISMO codigo C que corre en el ESP32).
 *
 *   gcc -O2 -DPRUEBA_PC -DREENTRENO_EPOCAS=30 -I../src prueba_reentreno.c ../src/modelo_ia.c
 *       ../src/reentreno.c -lm -o prueba_reentreno
 *   prueba_reentreno <datos_tumaco_2022_2024.csv> [anio]
 *
 * Toma 2000 horas normales del anio indicado (2024 por defecto, no visto por el modelo de
 * fabrica), las re-entrena y muestra falsas alarmas y deteccion antes y despues. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "modelo_ia.h"
#include "reentreno.h"

#define CAP 2000

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "uso: %s datos.csv [anio]\n", argv[0]); return 1; }
    const char *anio = argc > 2 ? argv[2] : "2024";
    FILE *f = fopen(argv[1], "r");
    if (!f) { perror(argv[1]); return 1; }
    srand(7);
    static float X[CAP][IA_ENTRADAS];
    char linea[256];
    int n = 0, vistas = 0;
    fgets(linea, sizeof(linea), f);
    while (fgets(linea, sizeof(linea), f)) {           /* hora,temp,hum,temp_suelo,luz_lux,lluvia */
        if (strncmp(linea, anio, 4) != 0) continue;
        float x[IA_ENTRADAS];
        if (sscanf(strchr(linea, ',') + 1, "%f,%f,%f,%f", &x[0], &x[1], &x[2], &x[3]) != 4) continue;
        if (n < CAP) memcpy(X[n++], x, sizeof(x));      /* reservorio, igual que en el ESP32 */
        else { int j = rand() % (vistas + 1); if (j < CAP) memcpy(X[j], x, sizeof(x)); }
        vistas++;
    }
    fclose(f);

    ia_modelo_t fab, nuevo;
    ia_modelo_fabrica(&fab);
    printf("Modelo de fabrica: %d parametros, umbral %.4f\n", ia_parametros(), fab.umbral);
    float ej[IA_ENTRADAS] = { 24.0f, 80.0f, 23.0f, 905.0f };
    printf("Puntaje de ejemplo (24 C, 80 %%, suelo 23 C, 905 lx): %.4f\n", ia_puntaje(&fab, ej));
    printf("Muestras: %d de %d horas de %s\n\n", n, vistas, anio);

    reentreno_estado_t r = { 0 };
    bool adoptar = reentreno_procesar(X, n, &fab, &nuevo, &r);
    printf("Entrenamiento: %lu muestras, %lu de validacion, %lu epocas, %lu ms en el PC (%.2f us/muestra)\n",
           (unsigned long)r.muestras, (unsigned long)r.validacion, (unsigned long)r.epocas,
           (unsigned long)r.entreno_ms, r.us_por_muestra);
    printf("Error medio:   %.4f -> %.4f\n", r.error_ini, r.error_fin);
    printf("Umbral:        %.4f -> %.4f\n", r.umbral_antes, r.umbral_despues);
    printf("Falsas alarmas en validacion: %.2f %% -> %.2f %%\n", 100 * r.falsas_antes, 100 * r.falsas_despues);
    printf("Fallas inyectadas detectadas por el nuevo: %.1f %%\n", 100 * r.deteccion);
    printf("Decision: %s\n", adoptar ? "ADOPTAR" : "conservar el actual");
    return 0;
}
