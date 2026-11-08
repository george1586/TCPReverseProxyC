# TCP reverse proxy — C++17 / Linux

Proxy TCP nonblocking bazat pe epoll edge-triggered, cu un socket backend separat pentru fiecare
client. Cele trei backenduri echo returneaza automat exact octetii primiti.

## Starea proiectului

Implementat in aceasta etapa:

- least-connections, cu rotatie la egalitate si contoare eliberate la inchidere;
- izolarea fluxurilor client-backend, inclusiv date binare;
- conectare nonblocking, cu timeout de 5 secunde;
- buffere limitate la 256 KiB pe directie si backpressure;
- tratarea scrierilor partiale, EAGAIN, reseturilor si half-close;
- maximum 100 de conexiuni simultane per proces;
- proxy si backenduri independente de stdin; oprire prin Ctrl+C/SIGTERM;
- teste automate de integrare pe porturi temporare.

Asocierea unui backend pe durata unei conexiuni TCP nu reprezinta sticky sessions
intre reconectari. Aceasta extensie nu este inca implementata.

## Dezvoltare pe Windows cu WSL

Ruleaza comenzile urmatoare in Ubuntu WSL, nu in PowerShell:

```bash
sudo apt update
sudo apt install build-essential python3
cd "/mnt/c/Users/Danut Spafiu/Desktop/TCPReverseProxyC"
make all
make test
```

Proiectul foloseste API-uri Linux (epoll, accept4). Nu se compileaza direct cu
MinGW pe Windows. Nu necesita OpenSSL pentru aceasta etapa, deoarece TLS urmeaza.

## Pornire manuala

Daca ruleaza versiunea veche din /tmp/tcprp-*, opreste-o cu Ctrl+C in cele cinci
terminale inainte sa pornesti versiunea noua pe aceleasi porturi. Recompilarea nu
actualizeaza procesele deja pornite.

In terminale WSL separate, din directorul proiectului:

```bash
./server1
./server2
./server3
./revproxy
./client1
```

Fiecare comanda se ruleaza in propriul terminal. Scrie un mesaj in client si apasa
Enter: backendul il returneaza automat. Nu mai este necesar sa tastezi in backend.
Clientii client1..client4 sunt utilitare interactive vechi, pentru verificari
manuale simple; testele de corectitudine folosesc socketuri Python.

Adresele implicite sunt IPv4 loopback: proxy 127.0.0.1:3490, backenduri
127.0.0.1:3491, :3492 si :3493. Pentru testarea altor porturi:

```bash
./server1 4491
./server2 4492
./server3 4493
./revproxy 4490 127.0.0.1 127.0.0.1:4491 127.0.0.1:4492 127.0.0.1:4493
```

Interfata:

```text
serverN [listen-port [listen-ipv4]]
revproxy [listen-port [listen-ipv4 [backend-ipv4:port ...]]]
```

Sunt acceptate momentan adrese IPv4 numerice. Implicit ascultarea este locala;
0.0.0.0 poate fi transmis explicit pentru alte interfete. Backendurile sunt
selectate la acceptare; numarul activ include si conexiunile in curs de conectare.
Daca backendul ales refuza conexiunea, clientul este inchis. Nu exista inca retry,
health checks sau excludere automata a unui backend cazut. O eroare fatala de socket
inchide perechea; un EOF normal este propagat prin shutdown dupa golirea bufferului.

## Teste

```bash
make test
```

Suita porneste procese proprii cu stdin inchis si porturi efemere, apoi le opreste.
Nu foloseste porturile demonstratiei si nu opreste programele pornite manual.
Cele sapte teste verifica izolarea a noua clienti, date binare, transfer de 4 MiB cu cititor lent,
half-close in ambele directii, reseturi, supravietuirea sesiunilor neafectate de caderea unui backend,
limita de 100 de clienti si reutilizarea capacitatii, least-connections cu backenduri
identificabile si inchiderea clientului cand backendul nu este disponibil.
Acestea sunt teste de corectitudine, nu rezultate de benchmark.

## Etape ramase pentru cerintele complete

1. Round-robin configurabil, Docker Compose cu trei backenduri si health checks
   periodice cu reincluderea backendurilor recuperate.
2. Sticky sessions intre reconectari, cu expirare si fallback.
3. Configuratie externa, reload validat fara restart.
4. Rate limiting per IP si blocare IP-uri.
5. Terminare TLS cu OpenSSL.
6. Benchmark reproductibil: debit, latente p50/p95/p99, erori si mediul de masurare.