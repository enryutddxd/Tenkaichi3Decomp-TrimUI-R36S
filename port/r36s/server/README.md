# Dragon Net Battle: servidor

`worker.js` y `schema.sql` forman el tablero de salas (un Cloudflare Worker con una base D1). Las consolas publican y
buscan salas ahí.

Cada consola intenta primero conectarse directo, con STUN, UPnP y abriendo el paso por los dos lados. Si no lo
consigue, la pelea pasa por el relevo TURN de Cloudflare. Solo la consola que crea la sala usa el relevo: pide una
dirección en el servidor TURN y la publica en el tablero.

## Configurar el relevo (Cloudflare Realtime TURN)

1. En dash.cloudflare.com, entra a Realtime > TURN Server > Create y ponle de nombre `dnb`. Copia el **Turn Token ID**
   y el **API Token**.
2. En el Worker, entra a Settings > Variables and Secrets y agrega:
   - `TURN_KEY_ID`: el Turn Token ID (tipo Text)
   - `TURN_KEY_API_TOKEN`: el API Token (tipo Secret)
3. Despliega el Worker. `GET /turn` debe responder dos textos separados por un tabulador: el usuario y la contraseña
   temporales.

Cloudflare incluye 1,000 GB gratis al mes; arriba de eso cobra $0.05 USD por GB.
