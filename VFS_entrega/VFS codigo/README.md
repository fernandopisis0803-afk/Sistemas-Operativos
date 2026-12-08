# Sistema de Archivos Virtual basado en nodos-i

## Requisitos
- Linux, WSL o macOS
- GCC y Make
- No requiere bibliotecas externas

## Compilación
```bash
make
```
También se puede compilar directamente:
```bash
gcc -std=c11 -Wall -Wextra -Wpedantic -O2 vfs.c -o vfs
```

## Uso

Formatear un disco de 8 MB:
```bash
./vfs formatear sistema.vfs 8
```
Forzar el formateo sin confirmación:
```bash
./vfs formatear sistema.vfs 8 -f
```

Copiar del sistema real al VFS:
```bash
./vfs copiar rv sistema.vfs ./documento.pdf doc_clase.pdf
```

Extraer del VFS al sistema real:
```bash
./vfs copiar vr sistema.vfs doc_clase.pdf ./copia_documento.pdf
```

Eliminar un archivo virtual:
```bash
./vfs borrar sistema.vfs doc_clase.pdf
```

Listar archivos y estadísticas:
```bash
./vfs listar sistema.vfs
```

## Diseño del disco

- Bloque de 1024 bytes.
- Superbloque en el bloque 0.
- Bitmap de nodos-i en el bloque 1.
- Bitmap de datos a partir del bloque 2.
- 128 nodos-i de 64 bytes.
- Directorio raíz de 128 entradas de 32 bytes.
- Área de datos al final del archivo.

Los apuntadores almacenan números de bloque absolutos del archivo `.vfs`.
Cada nodo-i dispone de 10 apuntadores directos, uno indirecto simple y uno
indirecto doble. Los bloques de índices también se reservan en el bitmap del
área de datos.

## Pruebas recomendadas

```bash
# Archivo pequeño: directo
printf 'Prueba VFS\n' > pequeno.txt
./vfs copiar rv sistema.vfs pequeno.txt pequeno.txt
./vfs copiar vr sistema.vfs pequeno.txt pequeno_extraido.txt
cmp pequeno.txt pequeno_extraido.txt

# Archivo mediano: indirecto simple
dd if=/dev/urandom of=mediano.bin bs=1024 count=50
./vfs copiar rv sistema.vfs mediano.bin mediano.bin
./vfs copiar vr sistema.vfs mediano.bin mediano_extraido.bin
sha256sum mediano.bin mediano_extraido.bin

# Archivo grande: indirecto doble (más de 266 KB)
dd if=/dev/urandom of=grande.bin bs=1024 count=500
./vfs copiar rv sistema.vfs grande.bin grande.bin
./vfs copiar vr sistema.vfs grande.bin grande_extraido.bin
sha256sum grande.bin grande_extraido.bin

./vfs listar sistema.vfs
./vfs borrar sistema.vfs mediano.bin
./vfs listar sistema.vfs
```

## Notas de implementación

El programa accede al archivo virtual por bloques/estructuras con `fseek`,
`fread` y `fwrite`; no carga el disco virtual completo en memoria. El tamaño
máximo teórico de datos direccionables por un nodo-i es 65,802 bloques.
El tamaño real también está limitado por la capacidad del disco virtual.

La especificación no fija explícitamente el número de entradas del directorio
ni el tamaño de cada entrada; esta implementación adopta 128 entradas de
32 bytes (27 caracteres para el nombre y un `uint32_t` para el nodo-i).
