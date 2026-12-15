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
- **`proxy__upload`** `{local_path, remote_path?, overwrite?}` – carica un file
  da questo computer nella cartella condivisa del server (`upload_dir/remote_path`,
  la stessa per tutti i client) e restituisce il percorso assoluto sul server, da
  passare ai tool degli MCP remoti (che non vedono i file locali del client).
  `upload_dir` è per default `/srv/mcp/files`, la cartella permessa al servizio
  `filesystem` fornito: i suoi tool leggono e scrivono i file caricati e possono
  creare sottocartelle. Gli altri MCP che devono usare i file caricati vanno
  configurati con la stessa cartella. Vedi [File condivisi, lock e
  replica](#file-condivisi-lock-e-replica).
- **`proxy__download`** `{remote_path, local_path, overwrite?}` – scarica sul
  computer locale un file della cartella condivisa del server (`upload_dir`,
  restituita da `proxy__upload` come `root`): per recuperare l'output di un tool
  remoto, fargli scrivere il file in quella cartella. `remote_path` è relativo alla cartella o un percorso assoluto al suo
  interno; `local_path` è un file o una cartella esistente. Il contenuto è
  verificato con sha256.
- **`proxy__files`** `{remote_path?, recursive?}` – elenca i file della cartella
  condivisa del server (o di una sua sottocartella): percorso relativo, tipo,
  dimensione, data di modifica (UTC) e `[locked]` per i file aperti in quel
  momento. Ricorsivo per default; i link che portano fuori dalla cartella e i
  file interni (`.lock`, temporanei) non vengono mostrati.
- **`proxy__nodes`** – elenca le macchine che eseguono gli MCP: il server e i
  nodi worker collegati, con il benchmark di ciascuno (CPU, RAM libera/totale,
  velocità di CPU e memoria, punteggio rispetto al server = 100), le chiamate in
  corso e i processi che ognuno esegue per ogni servizio.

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

### Cartella di configurazione

Su Linux l'installazione (`cmake --install`, o l'ebuild Gentoo) crea:

```
/etc/mcp-proxy-server/
├── mcp-proxy-server.json      configurazione principale
├── server.crt                 chiave pubblica (certificato TLS)   } create da
├── server.key                 chiave segreta (permessi 600)       } mcp-proxy-gen-tls
├── mcp-available.d/           servizi disponibili, un file NOME.json ciascuno
│   ├── filesystem.json
│   ├── fetch.json …
└── mcp-enabled.d/             link ai servizi abilitati
    └── filesystem.json -> ../mcp-available.d/filesystem.json

/srv/mcp/files/                      file caricati dai client (upload_dir), visibili al servizio filesystem
└── laptop-mario/boards/main.dsn
```

(con un prefisso diverso da `/usr` la cartella è `<prefisso>/etc/mcp-proxy-server`;
si cambia con `-DMCP_PROXY_CONFDIR=…`). `mcp-proxy-server` senza `--config`
legge `/etc/mcp-proxy-server/mcp-proxy-server.json`.

### Configurazione principale

File JSON con commenti ammessi (modello: [etc/mcp-proxy-server.json](etc/mcp-proxy-server.json)).
I percorsi relativi sono risolti rispetto alla cartella del file.

| Chiave                  | Default       | Significato |
|-------------------------|---------------|-------------|
| `listen.host`           | `127.0.0.1`   | IP sul quale aprire il server (`0.0.0.0` = tutte le interfacce) |
| `listen.port`           | `8765`        | porta sulla quale aprire il server |
| `public_key_file`       | –             | certificato TLS (PEM): se presente il server parla HTTPS |
| `secret_key_file`       | –             | chiave segreta TLS (PEM); firma anche le chiavi dei client |
| `max_workers`           | `32`          | numero massimo di richieste servite in parallelo (thread di lavoro, 4–4096); ogni client connesso ne occupa uno con il long-poll degli aggiornamenti |
| `services_dir`          | –             | cartella dei servizi abilitati (`mcp-enabled.d`) |
| `revoked_clients`       | `[]`          | nomi dei client le cui chiavi vengono rifiutate |
| `workers.allowed_clients` | `[]`        | client che possono collegarsi come nodi worker (`"*"` = tutti); vuoto = worker disattivati |
| `benchmark_ms`          | `1500`        | durata del benchmark della macchina all'avvio (0 = nessun benchmark) |
| `upload_dir`            | –             | cartella condivisa dei file (`proxy__upload`/`download`/`files`, replica sui worker), la stessa per tutti i client (installata: `/srv/mcp/files`, la cartella del servizio `filesystem`); assente = trasferimento file disattivato |
| `lock_wait_ms`          | `30000`       | quanto un'apertura attende il `.lock` di un altro prima di rinunciare (errore 423) |
| `lock_stale_sec`        | `600`         | un `.lock` più vecchio è considerato lasciato da un crash e rimosso |
| `max_upload_mb`         | `100`         | dimensione massima di un file caricato |
| `max_download_mb`       | `100`         | dimensione massima di un file scaricato |
| `client_keys`           | `true`        | accetta le chiavi create da `mcp-proxy-keygen` |
| `auth_token`            | –             | token condiviso accettato in aggiunta alle chiavi (sconsigliato) |
| `refresh_interval_sec`  | `0`           | rilettura periodica delle liste (per MCP che non inviano `list_changed`) |
| `request_timeout_ms`    | `120000`      | timeout delle chiamate inoltrate |
| `connect_timeout_ms`    | `30000`       | timeout di initialize e delle liste |
| `mcpServers`            | –             | server definiti direttamente qui, come nei file dei servizi |

`listen`, chiavi, `max_workers` e `benchmark_ms` sono letti all'avvio; servizi
abilitati, `pool`, `revoked_clients`, `workers.allowed_clients` e timeout vengono
applicati a caldo (controllo ogni 2 s).

### Servizi: mcp-available.d e mcp-enabled.d

Ogni servizio è un file `NOME.json` in `mcp-available.d` con la struttura JSON
di Claude (`claude_desktop_config.json`); un file può definire anche più server:

```json
{
  "mcpServers": {
    "filesystem": {
      "command": "npx",
      "args": ["-y", "@modelcontextprotocol/server-filesystem", "/srv/mcp/files"],
      "env": { "VAR": "valore" }
    }
  }
}
```

Un server stdio ha `command`, `args`, `env`, `cwd`; uno Streamable HTTP ha `url`
e `headers`; `"disabled": true` lo esclude. `"request_timeout_ms"` (1000–86400000)
sostituisce per quel servizio il timeout globale delle chiamate, per i tool che
lavorano a lungo; `mcp-proxy-client` lo legge dal catalogo e lo usa a meno che
non sia stato avviato con `--timeout-ms`. I nomi dei server (le chiavi di
`mcpServers`, che diventano i prefissi dei tool) ammettono `A-Z a-z 0-9 _ -`.

```sh
mcp-proxy-services list                     # servizi disponibili e stato
mcp-proxy-services enable filesystem git    # crea i link in mcp-enabled.d
mcp-proxy-services disable git              # rimuove il link
mcp-proxy-services reload                   # riavvia tutti i servizi e ricarica i tool
mcp-proxy-services reload freerouting       # solo quelli indicati
mcp-proxy-services reload -n                # ricarica gli elenchi dei tool senza riavviare
```

Il server in esecuzione avvia o ferma i server MCP entro pochi secondi. Un file
di servizio non valido viene segnalato nel log e ignorato senza toccare gli
altri; `mcp-proxy-server --check-config` mostra la configurazione risultante.
Opzione `-C CARTELLA` (o `MCP_PROXY_CONFDIR`) per una cartella diversa.

`reload` serve dopo aver aggiornato un server MCP (nuova versione, nuovi tool):
chiede al server in esecuzione di riavviare i servizi, attende che siano pronti
e stampa per ciascuno lo stato e il numero di tool; i client ricevono subito il
nuovo elenco. Usa `mcp-proxy-server --reload-services [--service NOME]
[--no-restart]`, che si autentica con una chiave valida 5 minuti firmata con
`secret_key_file` (quindi va eseguito come root, come `mcp-proxy-keygen`) e
verifica che il server presenti esattamente il certificato `public_key_file`.
Codice di uscita 3 se un servizio non è pronto.

Anche i pacchetti dei server MCP possono installare il proprio servizio in
`mcp-available.d`: [ngspice-mcp](https://github.com/gcampagnoli/ngspice-mcp)
(simulazioni SPICE con ngspice; su Gentoo `sci-electronics/ngspice-mcp`) installa
`ngspice.json`, da abilitare con `mcp-proxy-services enable ngspice`. I client
possono simulare un netlist passato come testo (`ngspice__simulate`) o caricato con
`proxy__upload` (`ngspice__simulate_file` con il percorso restituito, `save_raw` per
riprendere i risultati completi con `proxy__download`).

### Pool di processi e nodi worker

Senza altre indicazioni ogni servizio è un solo processo che riceve tutte le
chiamate insieme. Con la chiave `pool` nel file del servizio diventa un pool di
processi dello stesso MCP, gestito come un pool di thread: ogni processo
accetta `concurrency` chiamate alla volta, una chiamata prende uno slot libero
e, se sono tutti occupati, attende in coda (fino al proprio timeout).

```json
{
  "mcpServers": {
    "freerouting": {
      "command": "/usr/bin/freerouting-mcp",
      "pool": {
        "instances": 2,
        "concurrency": 1,
        "ram_mb": 2048,
        "workers": true,
        "worker_instances": "auto"
      }
    }
  }
}
```

| Chiave di `pool` | Default | Significato |
|---|---|---|
| `instances` | `1` | processi sul server (0–64, `"auto"`); `0` = solo sui nodi worker |
| `concurrency` | `1` | chiamate in parallelo per processo (`0` = illimitate) |
| `ram_mb` | `512` | memoria che serve a un processo: con `"auto"` i processi sono uno per CPU logica, ma non più di quanti ne stanno nell'80% della RAM libera |
| `workers` | `false` | anche i nodi worker possono eseguire il servizio |
| `worker_instances` | `"auto"` | processi su ogni nodo worker (1–64, `"auto"`) |

**Nodi worker.** Un altro `mcp-proxy-client`, avviato con `--worker`, si collega
al server come slave: misura CPU e RAM della propria macchina, si registra,
riceve dal server le definizioni dei servizi con `pool.workers: true`, li avvia
in locale e da quel momento esegue una parte delle loro chiamate. La
connessione parte sempre dal worker (long-poll HTTPS), quindi il worker può
stare dietro NAT o firewall.

```sh
# sul server: generare una chiave per il worker e abilitarla
mcp-proxy-keygen worker-officina
#   /etc/mcp-proxy-server/mcp-proxy-server.json:
#   "workers": { "allowed_clients": ["worker-officina"] }

# sulla macchina worker (servono gli stessi comandi dei servizi, es. freerouting-mcp)
mcp-proxy-client --server https://server:8765 --ca-cert server.crt \
    --token mcpk1.worker-officina.0.… --worker [--name officina] \
    [--services freerouting,ngspice] [--instances N]
```

**Benchmark e scelta della macchina.** Server e worker misurano all'avvio la
propria macchina: CPU logiche e modello, RAM totale e libera, throughput
SHA-256 su un thread e su tutti i core, banda di memoria (`--benchmark` su
entrambi i programmi stampa il risultato). Il punteggio di un worker è relativo
al server (= 100): 60% CPU multi-core, 25% CPU single-thread, 15% memoria. Ogni
chiamata va allo slot libero della macchina più veloce, cioè quella con la
CPU single-thread migliore, rallentata in proporzione quando esegue già più
chiamate di quante CPU abbia; la RAM libera limita quanti processi vengono
avviati (`"auto"`). `proxy__nodes` e `GET /v1/nodes` mostrano benchmark, carico,
chiamate completate e fallite di ogni nodo; `proxy__status` mostra per ogni
servizio processi pronti, slot, chiamate in corso e in coda.

Un servizio con `instances: 0` esiste solo finché è collegato almeno un worker
che lo esegue (l'elenco dei suoi tool arriva dal worker). Se un worker si
ferma (`SIGINT`/`SIGTERM`, Ctrl+C/Ctrl+Break) si cancella dal server; se è il server a
chiudersi, avvisa i worker, che chiudono in ordine i loro servizi e aspettano che torni; se sparisce
senza farlo viene rimosso dopo 15 s senza contatti. Le chiamate che non gli
erano ancora state consegnate passano a un'altra macchina; quelle in corso
falliscono con un errore. Se il server si riavvia, il worker si registra di
nuovo da solo; se cambiano i servizi per i worker, li riavvia.

> **Sicurezza.** Il server invia ai worker la definizione completa dei servizi
> (comando, argomenti e variabili d'ambiente, comprese eventuali chiavi API) e
> il worker esegue quei comandi: abilitare solo client fidati in
> `workers.allowed_clients`, usare `--ca-cert` sul worker e non marcare
> `workers: true` servizi che lavorano su file del server (come `filesystem`).
>
> **Thread.** Ogni chiamata in corso o in coda occupa un thread HTTP del server,
> così come il long-poll di ogni client e di ogni worker. Il server riserva i
> thread per i long-poll e per i risultati dei worker e rifiuta le chiamate
> oltre il limite: con molti client, worker o chiamate parallele aumentare
> `max_workers`.

### File condivisi, lock e replica

`upload_dir` è un'unica cartella condivisa da tutti i client (non ci sono più
sottocartelle per client: chi aveva file in `upload_dir/<client>/` li ritrova lì
come normale sottocartella).

**Lock.** Quando il proxy apre un file (scrittura di un upload, lettura per un
download, cancellazione, copia della replica) crea accanto `<file>.lock`, in
modo esclusivo, con chi lo tiene (`owner`, `op`, `host`, `pid`, `since`), e lo
cancella appena chiude il file. Chi trova il lock attende fino a `lock_wait_ms`
e poi riceve l'errore 423 *locked*; un lock più vecchio di `lock_stale_sec` è
residuo di un crash e viene rimosso. I file vengono sempre scritti in un file
temporaneo e rinominati, quindi nessuno legge mai mezzo file. `.lock`, file
temporanei e `.mcp-proxy-root` (identificativo della cartella) non sono mai
elencati né replicati, e non si possono caricare con quei nomi.

**Replica su richiesta.** I nodi worker eseguono i tool sulla propria macchina:
quando una chiamata nomina nei suoi argomenti un percorso della cartella
condivisa (`/srv/mcp/files/boards/x.dsn`, anche dentro stringhe come
`--in=/srv/mcp/files/x.dsn`), il worker chiede al server lo stato di quei file
(o di quelle cartelle, con le sottocartelle) e scarica solo quelli mancanti o
cambiati (confronto sha256), cancellando le copie di file che il server non ha
più. Dopo la chiamata rimanda al server ciò che il tool ha creato, modificato o
cancellato nei percorsi nominati e nelle cartelle che contengono i file
nominati (così un `x.ses` scritto accanto a `x.dsn` torna indietro), prima che
la risposta arrivi al client. Ogni scrittura sul server è condizionata allo
sha256 da cui il worker è partito: un file cambiato nel frattempo da altri non
viene sovrascritto (il worker lo segnala nel log).

La copia sta in `--files-dir DIR` (default: lo stesso percorso del server). Se
la cartella del worker è diversa, i percorsi negli argomenti vengono riscritti
verso la copia locale e quelli nel risultato di nuovo verso il server. Se la
cartella è la stessa del server (stessa macchina o mount condiviso, riconosciuta
da `.mcp-proxy-root`) non viene copiato niente. `--no-sync` disattiva la
replica. I client normali usano `proxy__upload` e `proxy__download`.

### Chiavi

`mcp-proxy-gen-tls` crea `server.crt` (pubblica, autofirmata, valida 10 anni)
e `server.key` (segreta). Il certificato contiene sempre il nome host locale,
`localhost` e gli IP locali; **il nome pubblico con cui i client raggiungono il
server va indicato con `-n`**, altrimenti il client rifiuta la connessione
(`SSL server hostname verification failed`). Per cambiare o aggiungere nomi
dopo l'installazione si rigenera solo il certificato, mantenendo la chiave
segreta e quindi le chiavi dei client:

```sh
mcp-proxy-gen-tls -k -n mcp.example.com -n 203.0.113.10
# riavviare mcp-proxy-server e copiare il nuovo server.crt sui client
```

Opzioni: `-d CARTELLA`, `-n NOME` (ripetibile, il primo diventa il CN),
`-s DNS:nome,IP:indirizzo` per voci aggiuntive, `-D GIORNI`, `-k` nuovo
certificato con la chiave esistente, `-f` nuova coppia di chiavi (revoca tutte
le chiavi dei client).

`mcp-proxy-keygen CLIENT` genera una chiave valida per un client:

```sh
mcp-proxy-keygen -d 365 laptop-mario
```

stampa la chiave (`mcpk1.laptop-mario.<scadenza>.<firma>`) e un esempio di
configurazione del client; con `-q` stampa solo la chiave. La chiave è firmata
(HMAC-SHA-256) con un segreto derivato da `server.key`: il server la verifica
senza archivio. Per revocare un client si aggiunge il nome a `revoked_clients`;
rigenerare `server.key` (`mcp-proxy-gen-tls -f`) revoca tutte le chiavi.
Equivalente: `mcp-proxy-server --gen-client-key NOME [--days N]`.

### Esecuzione

```sh
mcp-proxy-server                       # usa /etc/mcp-proxy-server/mcp-proxy-server.json
mcp-proxy-server --config altro.json --log-level debug
```

Opzioni: `--config`, `--host`, `--port`, `--token` (o `MCP_PROXY_TOKEN`),
`--gen-client-key NOME`, `--days N`, `--check-config`,
`--reload-services [--service NOME] [--no-restart]`,
`--log-level debug|info|warn|error`, `--shutdown-grace SEC`.

**Chiusura.** `SIGINT`/`SIGTERM` (Ctrl+C, `kill PID`), Ctrl+Break e `SIGHUP` (sessione ssh
chiusa; ignorato se il server è partito con `nohup`) chiudono il server in ordine: smette di
dare lavoro ai worker e li avvisa (ognuno chiude in ordine i suoi servizi e resta in attesa del
server), chiude i processi MCP locali (prima chiude il loro stdin e li lascia terminare da soli,
poi `SIGTERM`, poi `SIGKILL`), fa finire le chiamate in corso (falliscono con un errore) ed esce.
Se non basta entro `--shutdown-grace` secondi (default 10), o a un secondo segnale, termina i
processi MCP ed esce subito con codice 130. Ogni MCP gira in un gruppo di processi suo: il Ctrl+C
del terminale non lo raggiunge, quindi solo il proxy può chiuderlo.

Su Windows i comandi che non terminano in `.exe` (es. `npx`, `uvx`, `python`)
vengono lanciati tramite `cmd.exe /c`; ogni MCP gira in un job object, quindi
alla chiusura viene terminato l'intero albero di processi. Il trasporto SSE
legacy non è supportato.

> Senza `secret_key_file` né `auth_token` il server non chiede autenticazione:
> chi raggiunge la porta può usare tutti i tool. Senza `public_key_file` le
> chiavi viaggiano in chiaro.

### API HTTP

| Metodo e percorso | Corpo / parametri | Risposta |
|---|---|---|
| `GET /v1/health` (senza autenticazione) | | `{status, version, license, source}` |
| `GET /v1/catalog` | | `{version, servers:[{name, status, error, transport, serverInfo, instructions, tools, resources, resourceTemplates, prompts}]}` |
| `GET /v1/events` | `?since=N&timeout=S` (max 60) | `{version}` appena la versione è diversa da `N`, o allo scadere |
| `POST /v1/call` | `{server, method, params, timeout_ms?}` – metodi: `tools/call`, `resources/read`, `prompts/get`, `completion/complete`, `ping` | `{result}` oppure `{error:{code,message,data}}` |
| `POST /v1/upload` | `?path=REL&overwrite=0\|1&ifMatch=SHA\|none`, corpo = contenuto del file | `{path, relativePath, root, client, size, sha256}`; 400 percorso non valido, 403 upload disattivati, 409 file esistente o cambiato (`ifMatch`), 413 troppo grande, 423 file in uso (`.lock`) |
| `GET /v1/download` | `?path=REL\|ASSOLUTO` (solo dentro `upload_dir`, anche seguendo i link) | contenuto del file, header `X-Server-Path` e `X-Content-SHA256`; 400/403 percorso non valido o esterno, 404 inesistente, 413 troppo grande |
| `GET /v1/files` | `?path=SOTTOCARTELLA&recursive=0\|1` | `{root, path, entries: [{path, type, size, modified, locked?}], truncated}` (max 5000 voci) |
| `POST /v1/delete` | `{path, ifMatch?}` | `{ok, relativePath}`; 404 inesistente, 409 cambiato, 423 in uso |
| `POST /v1/files/describe` | `{paths: [REL...]}` (replica dei worker) | `{root, rootId, files: [{path, size, sha256, locked?}], directories, missing, truncated}` |
| `POST /v1/reload` | `{server?, restart?}` | `{version}` |
| `GET /v1/nodes` | | `{server: {name, benchmark, score, busy, services}, workers: [{id, name, client, address, benchmark, score, busy, queued, completed, failed, services}], servicesForWorkers}` |
| `POST /v1/workers/register` | `{name, version, benchmark, id?}` (client in `workers.allowed_clients`, altrimenti 403) | `{id, services, servicesSig, pollTimeoutSec, score, reference}` |
| `POST /v1/workers/poll` | `{id, servicesSig, waitSec, ramAvailableMB, services: {NOME: {status, capacity, instances, lists?}}}` | `{jobs: [{job, server, method, params, timeoutMs}], servicesSig}`; 404 = registrarsi di nuovo |
| `POST /v1/workers/result` | `{id, job, result}` oppure `{id, job, error}` | `{ok}` |
| `POST /v1/workers/unregister` | `{id}` | `{ok}` |

In `GET /v1/catalog` ogni server ha anche `pool: {instances, ready, slots, busy, queued, workersAllowed, workers}`.

## Client

```powershell
mcp-proxy-client --server https://host-remoto:8765 --ca-cert server.crt --token mcpk1.laptop-mario.0.…
```

`server.crt` è il certificato pubblico del server (copiarlo dal server, non è
segreto). Il nome usato in `--server` deve comparire nel certificato (vedi
`mcp-proxy-gen-tls -k -n NOME`). Nelle build Windows (MinGW) cpp-httplib non verifica
gli indirizzi IP nel certificato: collegarsi per nome host.

Esempio per Claude Desktop (`claude_desktop_config.json`) o `.mcp.json` di Claude Code:

```json
{
  "mcpServers": {
    "remote": {
      "command": "C:\\tools\\mcp-proxy-client.exe",
      "args": ["--server", "https://host-remoto:8765", "--ca-cert", "C:\\tools\\server.crt"],
      "env": { "MCP_PROXY_TOKEN": "mcpk1.laptop-mario.0.…" }
    }
  }
}
```

Opzioni: `--server URL` (o `MCP_PROXY_URL`; l'URL può contenere un prefisso di
percorso se il server è dietro un reverse proxy), `--token` (chiave del client
o token condiviso, o `MCP_PROXY_TOKEN`), `--ca-cert FILE`, `--insecure` (nessuna
verifica del certificato), `--separator`, `--local-prefix`, `--no-local-tools`,
`--timeout-ms`, `--log-level`. I log vanno su stderr; stdout è riservato al
protocollo MCP.

Modalità worker (vedi [Pool di processi e nodi worker](#pool-di-processi-e-nodi-worker)):
`--worker`, `--name NOME`, `--services A,B`, `--instances N`, `--bench-ms N`,
`--files-dir DIR`, `--no-sync`.
`--benchmark` misura la macchina, stampa il risultato in JSON ed esce.

Se il server remoto non è raggiungibile il client parte comunque (con i soli
tool locali), riprova con backoff e notifica l'host quando i tool arrivano.
Gli errori di trasporto in `tools/call` vengono restituiti come risultato con
`isError: true`, così il modello vede il motivo.

## Test

`tests/e2e_test.py` prepara una cartella di configurazione come quella
installata, avvia server, client, MCP stdio finti (`tests/mock_mcp_server.py`)
e un MCP Streamable HTTP finto (`tests/mock_http_mcp_server.py`), e verifica:
chiavi client (anche contro un'implementazione HMAC indipendente), chiavi
false o mancanti rifiutate, revoca, TLS, `--check-config`, prefissi, inoltro di
tool/resource/prompt, trasporto HTTP (JSON e SSE), propagazione di
`list_changed`, abilitazione e disabilitazione dei servizi, file di servizio
non valido, `proxy__reload`, `proxy__status`, `proxy__upload` (sottocartelle,
sovrascrittura, percorsi non sicuri, limite di dimensione, lettura del file da
parte di un tool remoto), `proxy__download` (file scritto da un tool remoto,
percorsi relativi e assoluti, sovrascrittura, percorsi esterni, fuga tramite
symlink), `proxy__files` (elenco ricorsivo, sottocartella, percorsi esterni), riconnessione dopo un crash,
pool di processi (chiamate in coda su slot limitati, processi distinti), benchmark
del server, nodo worker (client non autorizzato rifiutato, registrazione con
benchmark, chiamate distribuite fra server e worker, servizio eseguito solo dai
worker, `proxy__nodes`, cancellazione all'arresto del worker), cartella condivisa,
`.lock` (attesa, errore *locked*, lock residuo rimosso, nessun lock lasciato),
replica su richiesta verso il worker e ritorno dei file scritti dal tool
(percorsi riscritti, file aggiornato riscaricato, copia rimossa se cancellata
sul server).
Con `--scripts-dir` (impostato da `ctest` su Linux) usa anche gli script
`mcp-proxy-services`, `mcp-proxy-keygen` e `mcp-proxy-gen-tls`.

```sh
ctest --test-dir build --output-on-failure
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
src/common/   JSON-RPC, log, URL, processi figli (Win32 job object / POSIX fork),
              upstream stdio/HTTP e impostazioni pool, benchmark CPU/RAM,
              percorsi della cartella condivisa, .lock, scrittura atomica
src/server/   registry con pool, nodi worker, versioni e hot-reload, API HTTP, chiavi
src/common/crypto.*  SHA-256/HMAC e chiavi dei client
scripts/      mcp-proxy-services, mcp-proxy-keygen, mcp-proxy-gen-tls
etc/          configurazione installata e servizi d'esempio
src/client/   client dell'API, server MCP stdio con prefissi e notifiche, nodo worker,
              replica su richiesta dei file
tests/        test end-to-end e MCP finti
```
