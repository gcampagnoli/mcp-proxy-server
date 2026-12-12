# mcp-proxy-server

Proxy MCP client/server in C++17.

- **`mcp-proxy-server`** gira sulla macchina remota: si collega a più server MCP
  (processi stdio o endpoint Streamable HTTP), ne raccoglie tool, resource e
  prompt e li espone tramite una piccola API HTTP.
- **`mcp-proxy-client`** gira in locale come server MCP stdio (per Claude Desktop,
  Claude Code o qualsiasi host MCP): si collega al server remoto ed espone tutti i
  servizi con il **prefisso del server MCP remoto**, e inoltra le chiamate.

```
 host MCP locale ──stdio──▶ mcp-proxy-client ──HTTP(S)──▶ mcp-proxy-server ──stdio──▶ MCP "filesystem"
 (Claude, IDE…)            alpha__echo, fs__read_file…                     └──HTTP───▶ MCP "remote-docs"
```

## Nomi esposti

| Remoto                              | Esposto dal client                           |
|-------------------------------------|----------------------------------------------|
| tool `read_file` del server `fs`    | `fs__read_file`                              |
| prompt `greet` del server `alpha`   | `alpha__greet`                               |
| resource `file:///a.txt` di `fs`    | `mcp-proxy://fs/file:///a.txt`               |
| resource template `db://{id}`       | `mcp-proxy://db/db://{id}`                   |

Le descrizioni sono precedute da `[server]`. I nomi sono ristretti a `A-Z a-z 0-9 _ -`
e a 64 caratteri (i nomi più lunghi vengono troncati con un hash). Il separatore
si cambia con `--separator`.

## Reload e aggiornamenti

Il catalogo del server ha un numero di versione che cambia quando:

- un MCP remoto invia `notifications/tools|resources|prompts/list_changed`;
- il file di configurazione viene modificato (controllato ogni 2 s: server
  aggiunti, rimossi o cambiati vengono avviati/fermati/riavviati);
- un MCP remoto termina o si disconnette (i suoi tool spariscono e il server
  ritenta la connessione con backoff 2…60 s);
- viene chiamato `POST /v1/reload`;
- opzionalmente, ogni `refresh_interval_sec` secondi.

Il client tiene aperto un long-poll su `/v1/events`; a ogni cambio rilegge il
catalogo e invia all'host locale `notifications/tools/list_changed`,
`notifications/resources/list_changed` e `notifications/prompts/list_changed`
(solo per le liste effettivamente cambiate).

Il client esporta inoltre due tool propri:

- **`proxy__reload`** `{server?, restart?}` – fa rileggere la configurazione al
  server, riscarica le liste, riconnette i server in errore (con `restart: true`
  li riavvia), aggiorna i tool locali e restituisce lo stato.
- **`proxy__status`** – elenca i server remoti con stato, trasporto e numero di
  tool/resource/prompt.

(prefisso modificabile con `--local-prefix`, disattivabili con `--no-local-tools`).

## Compilazione

Requisiti: CMake ≥ 3.20, compilatore C++17 (GCC, Clang, MSVC, MinGW), OpenSSL 3
opzionale per HTTPS. Le dipendenze header-only
([nlohmann/json](https://github.com/nlohmann/json) 3.11.3,
[cpp-httplib](https://github.com/yhirose/cpp-httplib) 0.18.3) sono scaricate da
CMake.

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Opzioni CMake: `-DMCP_PROXY_WITH_TLS=OFF` (senza OpenSSL),
`-DMCP_PROXY_USE_SYSTEM_DEPS=ON` (usa le librerie installate),
`-DMCP_PROXY_STATIC=OFF` (MinGW: link dinamico).

Su Windows con MSYS2: `pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,openssl}`
e compilare dalla shell UCRT64 (o con `C:\msys64\ucrt64\bin` nel `PATH`).

## Server

```powershell
mcp-proxy-server --config mcp-proxy-server.json
```

Configurazione (vedi [examples/mcp-proxy-server.json](examples/mcp-proxy-server.json);
sono ammessi commenti, la chiave `mcpServers` è compatibile con quella di Claude Desktop):

| Chiave                  | Default       | Significato |
|-------------------------|---------------|-------------|
| `listen.host` / `.port` | `127.0.0.1` / `8765` | indirizzo di ascolto |
| `auth_token`            | –             | se impostato i client devono inviare `Authorization: Bearer <token>` |
| `tls.cert` / `tls.key`  | –             | file PEM: il server parla HTTPS |
| `refresh_interval_sec`  | `0`           | rilettura periodica delle liste (per MCP che non inviano `list_changed`) |
| `request_timeout_ms`    | `120000`      | timeout delle chiamate inoltrate |
| `connect_timeout_ms`    | `30000`       | timeout di initialize e delle liste |
| `mcpServers.<nome>`     |               | `{command, args, env, cwd, disabled}` (stdio) oppure `{url, headers, disabled}` (Streamable HTTP) |

I nomi dei server ammettono `A-Z a-z 0-9 _ -`. Su Windows i comandi che non
terminano in `.exe` (es. `npx`, `uvx`, `python`) vengono lanciati tramite
`cmd.exe /c`; ogni MCP gira in un job object, quindi alla chiusura viene
terminato l'intero albero di processi. Il trasporto SSE legacy non è supportato.

Opzioni da riga di comando: `--host`, `--port`, `--token` (o variabile
`MCP_PROXY_TOKEN`), `--tls-cert`, `--tls-key`, `--log-level debug|info|warn|error`.

> Se il server ascolta su un indirizzo diverso da localhost, impostare
> `auth_token` e preferibilmente TLS: chi raggiunge la porta può usare tutti i tool.

### API HTTP

| Metodo e percorso | Corpo / parametri | Risposta |
|---|---|---|
| `GET /v1/health` (senza autenticazione) | | `{status, version, license, source}` |
| `GET /v1/catalog` | | `{version, servers:[{name, status, error, transport, serverInfo, instructions, tools, resources, resourceTemplates, prompts}]}` |
| `GET /v1/events` | `?since=N&timeout=S` (max 60) | `{version}` appena la versione è diversa da `N`, o allo scadere |
| `POST /v1/call` | `{server, method, params, timeout_ms?}` – metodi: `tools/call`, `resources/read`, `prompts/get`, `completion/complete`, `ping` | `{result}` oppure `{error:{code,message,data}}` |
| `POST /v1/reload` | `{server?, restart?}` | `{version}` |

## Client

```powershell
mcp-proxy-client --server http://host-remoto:8765 --token change-me
```

Esempio per Claude Desktop (`claude_desktop_config.json`) o `.mcp.json` di Claude Code:

```json
{
  "mcpServers": {
    "remote": {
      "command": "C:\\tools\\mcp-proxy-client.exe",
      "args": ["--server", "https://host-remoto:8765"],
      "env": { "MCP_PROXY_TOKEN": "change-me" }
    }
  }
}
```

Opzioni: `--server URL` (o `MCP_PROXY_URL`; l'URL può contenere un prefisso di
percorso se il server è dietro un reverse proxy), `--token` (o
`MCP_PROXY_TOKEN`), `--separator`, `--local-prefix`, `--no-local-tools`,
`--timeout-ms`, `--log-level`. I log vanno su stderr; stdout è riservato al
protocollo MCP.

Se il server remoto non è raggiungibile il client parte comunque (con i soli
tool locali), riprova con backoff e notifica l'host quando i tool arrivano.
Gli errori di trasporto in `tools/call` vengono restituiti come risultato con
`isError: true`, così il modello vede il motivo.

## Test

`tests/e2e_test.py` avvia server, client, due MCP stdio finti
(`tests/mock_mcp_server.py`) e un MCP Streamable HTTP finto
(`tests/mock_http_mcp_server.py`), e verifica: autenticazione, prefissi,
inoltro di tool/resource/prompt, trasporto HTTP (JSON e SSE), propagazione di
`list_changed`, hot-reload della configurazione, `proxy__reload`,
`proxy__status`, riconnessione dopo il crash di un MCP remoto.

```powershell
python tests/e2e_test.py --server build/mcp-proxy-server.exe --client build/mcp-proxy-client.exe
```

## Licenza

Copyright (C) 2026 Giovanni Campagnoli

Distribuito con licenza [GNU Affero General Public License v3.0 o successiva](LICENSE)
(AGPL-3.0-or-later). Chi usa, modifica o integra questo codice deve rilasciare
con la stessa licenza il codice sorgente delle versioni che distribuisce **e**
di quelle che mette a disposizione di altri tramite rete (ad esempio un
`mcp-proxy-server` modificato raggiungibile da altri utenti).

## Struttura

```
src/common/   JSON-RPC, log, URL, processi figli (Win32 job object / POSIX fork)
src/server/   upstream stdio/HTTP, registry con versioni e hot-reload, API HTTP
src/client/   client dell'API, server MCP stdio con prefissi e notifiche
tests/        test end-to-end e MCP finti
```
