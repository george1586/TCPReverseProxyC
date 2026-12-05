# TCP load balancer / reverse proxy - C++17 / OpenSSL / Linux

Sunt implementate MVP-ul si toate extensiile cerute: round-robin, trei backenduri
Docker, health checks periodice, least-connections, sticky sessions intre
reconectari, rate limiting per IP, blocare IP/CIDR, terminare TLS, reload fara
restart si benchmark cu rezultate masurate.

## Pornire pe Windows cu Docker Desktop

Din PowerShell, in directorul proiectului, cu Docker Desktop pornit in modul Linux:

```powershell
docker compose up --build -d proxy
python tests/client.py "Salut prin proxy!"
docker compose logs -f proxy
```

Portul public este 127.0.0.1:3490. Backendurile nu publica porturi pe host; proxy-ul
le acceseaza prin reteaua Docker, folosind backend1:3491, backend2:3492, backend3:3493.
Fiecare client are propriul socket backend. Datele returnate sunt identice cu cele
trimise; backendul ales apare in logul assigned, nu este adaugat in fluxul TCP.

Daca portul 3490 este ocupat de programele vechi WSL, opreste-le cu Ctrl+C sau:

```powershell
$env:PROXY_PORT = '4490'
docker compose up --build -d proxy
python tests/client.py --port 4490 "Alt port"
```

Recompilarea nu actualizeaza executabilele /tmp/tcprp-* sau procesele deja pornite.

## TLS: client criptat, backend TCP

Genereaza certificate demo (self-signed, localhost, valabile 7 zile):

```powershell
docker compose --profile tools run --build --rm --no-deps certs
docker compose --profile tls up --build -d proxy-tls
python tests/client.py --tls --port 3443 --cafile certs/localhost.crt "Salut prin TLS!"
docker compose logs -f proxy-tls
```

Profilul TLS foloseste least-connections, sticky 300 secunde si token bucket de
20 conexiuni noi/secunda/IP, burst 40. Sunt acceptate TLS 1.2 si 1.3. Certificatul
si numele localhost sunt verificate de client; nu se dezactiveaza verificarea TLS.
Fluxul dintre proxy si backenduri este TCP necriptat, asa cum cere terminarea TLS.


Directorul certs/ este ignorat de Git si de contextul de build. Generatorul refuza
suprascrierea fisierelor existente. Cheia are permisiuni 0600 pe Linux; serviciul
Docker de generare atribuie cheia utilizatorului runtime UID 10001. Certificatul
este pentru demonstratie locala; pentru un deployment real se foloseste un
certificat si o cheie proprii. Portul TLS poate fi schimbat pe host prin TLS_PORT.

## Configuratie si reload fara restart

- config/proxy.conf: configuratia proxy-ului TCP; implicit round-robin, fara sticky
  si rate limiting, pentru a putea demonstra clar distributia MVP.
- config/proxy-tls.conf: configuratia profilului TLS, cu extensiile activate.

Formatul este key=value, cu comentarii #. backend si blocked_ip pot aparea repetat;
cheile necunoscute, duplicatele celorlalte chei si valorile invalide sunt respinse.
Caile certificatului si cheii sunt relative la directorul fisierului de configuratie.
Configuratia contine lista completa de backenduri, minimum unul.

| Cheie | Implicit | Comportament |
|---|---|---|
| listen_host / listen_port | 127.0.0.1 / 3490 | Listener IPv4; in Docker folosim 0.0.0.0 |
| algorithm | round-robin | round-robin sau least-connections |
| backend | obligatoriu | host:port, IPv4 sau nume DNS cu IPv4; maximum 128 |
| health_interval_ms / health_timeout_ms | 1000 / 500 | 50..60000 ms; interval intre runde si timeout TCP |
| sticky_seconds | 0 | 0 dezactiveaza; altfel TTL 1..86400 secunde de la ultima alocare |
| rate_per_second / rate_burst | 0 / 10 | 0 dezactiveaza; conexiuni noi/IP/secunda si capacitate token bucket |
| blocked_ip | fara reguli | IPv4 exact sau CIDR, de exemplu 192.0.2.0/24 |
| max_connections | 100 | 1..10000 sesiuni simultane, inclusiv conectare si handshake |
| handshake_timeout_ms | 5000 | Timeout handshake TLS, 100..60000 ms |
| tls_cert / tls_key | dezactivat | Ambele obligatorii pentru activarea TLS |

Dupa editarea configuratiei:

```powershell
docker compose kill -s SIGHUP proxy
docker compose logs --tail 30 proxy
```

Pentru profilul TLS, foloseste proxy-tls in loc de proxy. In WSL nativ, porneste cu
./revproxy --config PATH, apoi trimite kill -HUP PID. CLI-ul vechi este pastrat, dar
--config se foloseste exclusiv, fara alte optiuni CLI.

La reload, fisierul, certificatul, cheia si noul monitor de sanatate sunt pregatite
inainte de aplicare. Un esec produce reload rejected si pastreaza configuratia
functionala. Schimbarea listenerului necesita restart si este respinsa la reload.
Validarea si probele initiale pot introduce o scurta pauza; procesul si socketurile
existente raman deschise. Un backend eliminat primeste zero sesiuni noi, iar
conexiunile sale existente continua pana se inchid. Certificatele noi se aplica
handshake-urilor noi; sesiunile TLS existente isi pastreaza contextul anterior.
Schimbarea algoritmului nu reseteaza token bucket-urile. Schimbarea parametrilor de
rate limiting le reseteaza, iar schimbarea TTL-ului sticky goleste tabela sticky.

### Sticky, limitare si blocare

Sticky pastreaza asocierea IP sursa - backend intre conexiuni TCP diferite. Un
backend DOWN sau eliminat determina fallback la algoritmul selectat si actualizarea
asocierii. Dupa expirare, backendul este ales din nou. Clientii din acelasi NAT pot
avea acelasi IP si aceeasi afinitate; nu sunt folosite cookie-uri HTTP sau IP-uri
declarate de client. In Docker Desktop, mai multi clienti de pe host pot aparea
cu acelasi IP de gateway. Testele Linux folosesc IP-uri loopback diferite pentru
verificarea izolarii politicilor per IP.

Token bucket se verifica inainte de handshake TLS si conectarea la backend.
Conexiunile respinse sunt inchise si logate cu reason=rate-limit sau blocked-ip.
Blocarea se aplica sesiunilor noi; sesiunile existente continua. O limita de
conexiuni simultane este separata de rata conexiunilor noi. Tabelele sticky si
rate limiting au fiecare maximum 10000 IP-uri si sunt curatate periodic. La
saturarea tabelei rate sunt respinse IP-urile noi; la saturarea tabelei sticky,
IP-urile noi sunt distribuite fara memorarea afinitatii.

Pentru a demonstra blocarea tuturor conexiunilor noi, adauga temporar in config:

```text
blocked_ip=0.0.0.0/0
```

Trimite SIGHUP, observa respingerea clientilor noi, apoi elimina regula si trimite
din nou SIGHUP. Pentru rate limiting, seteaza rate_per_second=1 si rate_burst=1,
aplica reload si porneste doi clienti rapid. Primul trece, al doilea este respins;
dupa aproximativ o secunda bucket-ul permite din nou o conexiune.

### Rotatia certificatului fara restart

Genereaza un certificat nou intr-un director nou:

```powershell
docker compose --profile tools run --rm --no-deps certs python3 tests/generate_certs.py --out /certs/rotated --owner-uid 10001
```

In config/proxy-tls.conf schimba tls_cert in ../certs/rotated/localhost.crt si tls_key
in ../certs/rotated/localhost.key; apoi trimite SIGHUP serviciului proxy-tls. Clientii
noi folosesc --cafile certs/rotated/localhost.crt. Un certificat expirat trebuie
inlocuit in acelasi mod; nu este revendicata reinnoire automata.

## Round-robin, least-connections si health checks

Round-robin roteste intre backendurile UP, independent de numarul de conexiuni.
Least-connections alege backendul UP cu cele mai putine sesiuni active; la egalitate
roteste alegerea. Conexiunile in curs de conectare sunt incluse in contoare.

Probe TCP separate ruleaza periodic intr-un fir de executie separat, impreuna cu
rezolvarea DNS; nu sunt numarate ca sesiuni client. Sunt rezolvate din nou numele
la fiecare runda, inclusiv dupa recrearea unui container cu alt IP. TCP timeout nu
limiteaza timpul resolverului DNS al sistemului. O proba reusita inseamna UP, una
esuata inseamna DOWN; tranzitiile sunt logate. Bucla de transfer preia rezultatele
la cel mult aproximativ 250 ms. Runda urmatoare incepe la health_interval_ms dupa
terminarea rundei precedente.

```powershell
docker compose stop backend2
docker compose logs -f proxy
```

Asteapta health backend=backend2:3492 state=DOWN. Clientii noi merg numai la
backend1 si backend3. Apoi:

```powershell
docker compose start backend2
```

Dupa state=UP, backend2 reintra in rotatie. Cand toate backendurile sunt DOWN,
clientii noi sunt inchisi, dar proxy-ul ramane pornit si verifica recuperarea.
O cadere reala poate inchide sesiunile existente pe backendul afectat. Intre cadere
si detectare poate esua o conexiune noua; datele nu sunt retransmise automat catre
alt backend. Acest lucru evita duplicarea unor operatii TCP deja procesate.

## Dezvoltare nativa in Ubuntu WSL

```bash
sudo apt update
sudo apt install build-essential libssl-dev openssl python3
cd "/mnt/c/Users/Danut Spafiu/Desktop/TCPReverseProxyC"
make all
make test
```

Pentru prezentare si validare pe Windows recomandam Docker, care foloseste un
kernel Linux complet. WSL1 poate avea timeouturi intermitente la testul cu 100 de
conexiuni; testele Docker sunt verificarea de referinta. WSL2 poate fi folosit pentru
dezvoltare nativa. MinGW nu suporta API-urile Linux epoll/accept4 utilizate aici.

Programele pot fi pornite separat, din directorul proiectului:

```bash
./server1
./server2
./server3
./revproxy
./client1
```

Fiecare comanda se ruleaza in terminalul sau. Backendurile echo raspund automat.
CLI-ul vechi permite si alte porturi:

```bash
./server1 4491
./server2 4492
./server3 4493
./revproxy --algorithm least-connections 4490 127.0.0.1 localhost:4491 localhost:4492 localhost:4493
python3 tests/client.py --port 4490 "Salut din WSL!"
```

Proxy-ul si backendurile nu depind de stdin. Transferul foloseste epoll nonblocking,
buffere de maximum 256 KiB pe directie si backpressure. Sunt tratate scrierile
partiale, EAGAIN, reseturile si half-close. Conectarea la backend are timeout de
5 secunde. TLS gestioneaza WANT_READ/WANT_WRITE, handshake timeout si close_notify.
Un flux TLS inchis fara close_notify poate fi tratat ca eroare de transport.

## Teste automate si demonstratii

```powershell
docker compose --profile test run --build --rm --no-deps tests
python tests/docker_smoke.py
python tests/docker_features.py
```

Suita cuprinde 10 teste MVP si 15 teste de extensii. Acopera transfer binar de
4 MiB, backpressure, izolarea clientilor, half-close in ambele directii, reseturi,
capacitate, ambele algoritme, health checks fara trafic client, excludere si
recuperare, toate backendurile DOWN, sticky cu IP-uri distincte, expirare/fallback,
token bucket si refill, CIDR, reload atomic, pastrarea sesiunilor si drenarea unui
backend eliminat, TLS verificat, certificate server neacceptate de client si mesaje plaintext respinse,
timeout handshake, activarea TLS si rotatia certificatului fara restart.

Scripturile Docker folosesc proiecte, porturi, configuratii si certificate temporare
separate; nu editeaza configuratiile tale si nu opresc containerele pornite manual.
La final elimina doar containerele si retelele create de ele. Demo-ul features
verifica inclusiv ca ID-urile containerelor proxy raman aceleasi dupa reload.

## Benchmark cu rezultate masurate

Rezultatele reale sunt in benchmarks/latest.json si benchmarks/latest.md.
Comanda reproductibila, din PowerShell, dupa crearea directorului benchmarks:

```powershell
New-Item -ItemType Directory -Force benchmarks
docker compose --profile test run --build --rm --no-deps --volume "${PWD}/benchmarks:/results" tests python3 tests/benchmark.py --output /results/latest.json
```

Implicit: 240 de conexiuni, concurenta 24, 10 cereri/conexiune, payload 4096 octeti,
3 repetari pentru fiecare varianta: backend direct, round-robin, least-connections,
TLS + round-robin si TLS + least-connections. Exista un warm-up exclus din masurare.
Sticky si rate limiting sunt dezactivate pentru comparabilitate.

Se salveaza debitul cererilor, MiB/s de payload, RTT p50/p95/p99, timpul de conectare
si handshake separat, erorile, cererile nefinalizate, duratele, mediul si SHA-256 al
executabilelor. Clientul verifica datele, iar erorile nu sunt ascunse prin retry.
Raportul Markdown foloseste medianele celor trei rulari; JSON contine toate valorile.
Generatorul, proxy-ul si backendurile impart aceeasi masina/container. Este un test
closed-loop reproductibil, nu o garantie de capacitate de productie si nici o
comparatie de algoritmi sub durate de sesiune eterogene. Benchmarkul trebuie rulat
separat de suitele de teste si de alte incarcari intensive.

## Oprire

```powershell
docker compose --profile tls down
```

Referinte API: [OpenSSL SSL_write](https://docs.openssl.org/3.0/man3/SSL_write/),
[OpenSSL SSL_shutdown](https://docs.openssl.org/3.0/man3/SSL_shutdown/).