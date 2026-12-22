# Reglas del proyecto

- `sdkconfig` contiene credenciales. No abrirlo, leerlo, buscar dentro de él, mostrarlo ni copiar su contenido a respuestas, registros o herramientas.
- Aplicar la misma precaución a `sdkconfig.old` y a los archivos de configuración generados en `build/` que puedan contener esos valores. No incluirlos en búsquedas de texto ni en salidas de comandos.
- Se permite ejecutar herramientas de ESP-IDF (`idf.py build`, `menuconfig`, `flash`) que usan esa configuración internamente, sin inspeccionar ni revelar sus valores.
- Para entender las opciones del proyecto, consultar `main/Kconfig.projbuild` o `sdkconfig.defaults`.
