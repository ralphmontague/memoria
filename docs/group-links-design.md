# Certificates and QUIC between the servers of a group

Status: 2027-01-01, approved; the proposals of section 11 are accepted (user, 2027-01-01). All of it is built: `HrpcLinks` over QUIC with certificates (GL-a), msqld with them, `--copies-cert`, `--copies-key`, `--copies-ca` (GL-b), and names of hosts, `--copies-listen` (GL-c).

Without certificates the servers of a group talk over TCP, and whoever reaches a port is believed (`HrpcLinks::Settings::plain`, `msqld --copies-plain`). That is for a closed network only. This document says how a server knows who it talks to, and that nobody else reads it. It is for both users of `actors::HrpcLinks`: msqld with copies ([msqld-copies-design.md](msqld-copies-design.md)) and shards of actors on several servers ([shard-copies-design.md](shard-copies-design.md)).

## 1. In short

- **Links go over HRPC's own QUIC**, which is there ([hrpc-quic.md](hrpc-quic.md)): TLS 1.3 always, and both sides show a certificate.
- **The group has an authority of its own**, and each server a certificate with its name. A server is taken for number 3 only if its certificate has the name that the list of servers has for number 3.
- **A number that is not in the list is nobody**, whatever its certificate. So a server that is taken out of the list, or gets another name there, needs no list of revoked certificates.
- **New certificates are taken without a restart.** What expires is said weeks before.
- **The price**: about 10 µs more for a message there and back, and 1.2 GB/s at most through one thread on each side, not 5. A COMMIT waits for a disk's flush and a network, so it will hardly show.
- TCP without certificates stays, for a closed network, and has to be asked for as today.

## 2. What is there

| | |
|---|---|
| QUIC with certificates on both sides, and who the other one is (`Session::peer_identity()`) | built, tested, `[mtls]` |
| `HrpcLinks`: from each server a connection to each other one, over which it sends; a hello with the group, the numbers of both, the build, and since version 4 where the caller is called ([group-servers-design.md](group-servers-design.md), 17) | built, over TCP |
| a hello from a number that is not in the list, or that is for another server | refused |
| msqld with QUIC, `--tls-cert` and the like for its clients, `--service-keys` for services that it calls | built, and has nothing to do with the group |

`HrpcLinks` uses HRPC's sessions only. Two places know of TCP: the one that listens and the one that connects.

## 3. Against whom

| Who | What he can do today | With this |
|---|---|---|
| one who reads the network | reads each changed row and each message to an actor | nothing but sizes and times |
| one who can reach a port | says that he is server 2, votes, sends entries that the others apply, asks for whole databases | is refused before the first byte of ours |
| one on the way between two servers | the same, and changes what goes by | can cut the connection |
| one who has the key of server 3 | | is server 3 until it is taken out of the list or named anew there, and no other server |
| a server of the group that lies | | everything, as in any group by Raft: it is not made against that |
| one who has the authority's key | | is any server. It belongs on none of them |

Files on a server's disk are not encrypted by this, and its keys are as safe as its data directory.

## 4. Who is who

**An authority of the group's own.** `--copies-ca` is the only one that is believed, and there is no default. The system's list would let in everybody with a certificate for some name. Nor would public certificates do: a server's needs both uses here, for servers and for clients, and public authorities no longer give the second one. Let's Encrypt ended it in 2026 ([announcement](https://letsencrypt.org/2025/05/14/ending-tls-client-authentication/)).

**It should not be that of msqld's clients either** (`--tls-ca`). If one authority signs both, a client's certificate with a server's name would be that server.

**The name.** Each server of the list has one, and the certificate has to have it among its subject alternative names, as a DNS name or an IP address. Exactly that one: no `*`, and the CN is not looked at.

- It is the host of the address, if nothing else is said: `1=10.0.0.5:6000` wants `IP:10.0.0.5`.
- `1=db1.lab@10.0.0.5:6000` wants `DNS:db1.lab`. This is for two servers on one machine, for an address that changes, and for containers.
- Two servers of a list can't have one name, and the case of its letters makes no difference. A pattern in the list is refused.

**Both sides look.** Who connects knows the number that it calls, and checks the name before it says hello. Who is called takes the hello's number and checks that the caller's certificate has the name of that number. Everything after the hello is taken as from that number, as today. The same function does both.

*Not taken: any certificate of the authority is any server.* It is simpler, and a stolen key of one server would be a key of all of them, for good.

*Not taken: fingerprints in the list instead of an authority.* Each new certificate would change the list on all servers.

*Not taken: the number in the certificate*, as a URI of ours. Tools that give certificates give DNS names and addresses, and not all give URIs.

**A certificate for one use only** would be let in one way: one that is for servers only can be called and can't call. So a server refuses to start with one of its own (section 5).

**A key that was stolen.** The server gets a new certificate with another name, and the list gets this name. The old certificate is nobody's then. In msqld the list is read at a start, so the servers are restarted one after another, as for any change of the list. Lists of revoked certificates are not read.

## 5. Certificates that end

This is how such groups break in practice: everything runs for a year, the certificates end, nobody sees it, and at the next restart no server finds another one.

- **New files are taken at SIGHUP and `pg_reload_conf()`**, as `pg_hba.conf` is. They are checked first, as at a start. If something is wrong with them, the old ones stay and the log says why. New connections use the new files. Those that are there go on. The port's secret (section 7) stays that of the start.
- **A new authority**: the file may have several. First both are in it on all servers, then the servers get new certificates, then the old authority goes out.
- **A connection that is there is not cut when a certificate ends.** That would stop a group that works. A new one is refused, as TLS has it.
- **It is said in time.** From 30 days before the end, or from the last third of its life if that is shorter, the log has a line each day, about the server's own certificate and those of the servers that it is connected to. When it ends, that is said at once. `msql_group` has a column `certificate_until`.
- **What another server shows now is looked up**, by a handshake and nothing more, each 10 minutes, and sooner if its certificate ends soon. The connection that is there has the certificate that it began with. Without that a server whose certificate was replaced long ago would be warned of each day.
- **A start is refused** if the server's own certificate has ended, does not have its own name, is not for both uses, is not of the authority, or if others can read the key. For the key it is PostgreSQL's rule: it is the user's own and nobody else can read it, or it is root's and a group may. All of it is known before the first connection, so the error comes where the mistake was made.

The date that a server has matters here: one that is a year off finds all certificates ended.

## 6. QUIC or TLS over TCP

*Measured 2027-01-01, `build/release`, loopback, one thread for each side, the machine half busy with other work. A trial program, not kept: two processes, a link as `HrpcLinks` has it, a window of 16 MiB, certificates of P-256 on both sides.*

| | TCP, plain | QUIC |
|---|---|---|
| a message of 300 bytes and its answer, µs | 17.3 | 27.6 |
| messages of 1 MiB one after another, MB/s | 5,090 | 1,280 |
| a new connection with its hello, ms | 0.08 | 1.4 |

`benchmarks/hrpc_bench` has TLS over TCP too, by HTTP/2. There both sides are on one CPU, so all rates are lower:

| | TCP, plain | HTTP/2 over TLS | QUIC |
|---|---|---|---|
| a call and its answer, µs | 20.4 | 38.5 | 48.7 |
| a channel with messages of 64 KiB, MB/s | 1,356 | 462 to 556 | 494 to 502 |

**With shards of actors**, `benchmarks/copies_bench 3 16 CLIENTS 4 DIR 1 4` on 2027-01-01: three servers in one process, 16 shards, the stores in memory, so that no disk hides the links. The middle one of three runs each:

| | TCP, plain | QUIC |
|---|---|---|
| 1 client: answers a second | 6,629 | 5,968 |
| one waits, ms (half of them; 99 %) | 0.15; 0.22 | 0.16; 0.28 |
| 64 clients: answers a second | 92,850 | 75,674 |
| one waits, ms (half of them; 99 %) | 0.62; 2.62 | 0.81; 1.65 |

So at most a tenth less with one client and a fifth less with 64, where everything waits for the processor. On a disk, 64 clients got 1,339 and 1,259 answers a second over TCP, 1,224 and 1,177 over QUIC. With one client the disk's own swings were larger than any difference.

**A COMMIT of msqld**, `benchmarks/msqld_copies_bench.py` on the same day: three servers on one machine, the databases in memory, so that no flush hides the links. Two runs each:

| | Clients | TCP, plain: commits a second | median, ms | QUIC: commits a second | median, ms |
|---|---|---|---|---|---|
| INSERT of a row | 1 | 3,658; 3,672 | 0.27; 0.26 | 3,252; 3,362 | 0.30; 0.29 |
| | 8 | 9,285; 9,554 | 0.83; 0.79 | 8,597; 9,702 | 0.90; 0.76 |
| | 32 | 8,466; 8,688 | 3.71; 3.57 | 8,670; 8,890 | 3.54; 3.51 |
| INSERT of 1000 rows | 1 | 521; 511 | 1.79; 1.82 | 462; 458 | 1.99; 2.05 |
| | 8 | 130; 138 | 61.8; 58.4 | 146; 146 | 55.5; 55.6 |

One client waits 0.03 ms longer for a row, and gets a tenth less done. With more clients the two are the same within what the runs differ by. A flush of a disk takes longer than all of this.

**Where QUIC's time goes**, for large messages: encryption 41 %, the QUIC library 26 %, the kernel 14 %, our code 9 %. It is about 1.1 µs for a packet on each side, and 750 packets for a MiB.

So encryption costs about what it costs, by either way. What decides is the rest:

- **QUIC tells who the other one is**, and HTTP/2 does not yet.
- **QUIC sees that the other side is gone** by itself (section 7).
- TLS over TCP directly, without HTTP/2, would be a third transport of HRPC.

What QUIC lacks: some networks let no UDP through. Between servers of one owner this can be set. Where it can't, `--copies-plain` inside of a tunnel (WireGuard, IPsec) is a way, and the tunnel does what the certificates do here.

**What the rates mean.** 1,280 MB/s is about a network of 10 Gbit/s. Only the copy of a whole database to a server that lacks it comes near that. Entries are far below.

## 7. A server that is gone and comes back

The same trial: a message each 50 ms, the other server is killed by SIGKILL and started again 500 ms later. The times are from the kill.

| | It is seen after | Connected again after |
|---|---|---|
| TCP | 24 ms | 550 ms |
| QUIC, as HRPC sets it now (silence of 30 s) | **30,001 ms** | 30,006 ms |
| QUIC, silence of 3 s | 3,001 ms | 3,007 ms |
| QUIC, silence of 30 s, the port's secret is kept | 552 ms | 558 ms |

With TCP the kernel says that a process is gone. With QUIC nobody does: the new process does not know the connection, and can only say so in a way that the other side believes (a stateless reset) if it has the secret that the old one had. Half a minute without one of three servers after each crash is not acceptable. So two things are needed:

- **The port's secret is made of the server's private key** (HMAC-SHA256 with a label of its own), `QuicServerConfig::secret`. It is the same after a restart, no other file is needed, and who knows the key can do worse. After a change of the key the next restart is seen by the silence.
- **The silence is 3 seconds.** A server that hears of no leader for 1 to 2 seconds begins an election anyway (`Copies::Settings::tick`), so a link that is silent for longer is of no use. An idle connection sends something each 1.5 s by itself.

**Here QUIC is better than what we have.** A server that stands still, or whose machine lost its power, is seen after 3 seconds. The TCP link of the trial did not see one that stood still in 45 s, where the measurement ended. After a power cut the kernel repeats what was not received ever more rarely, so a server that is back after minutes may have to wait for its peers longer than needed. That was not measured. The plain links now have `TCP_USER_TIMEOUT` of 3 s and ask an idle connection each second. That sees a machine or a network that is gone. It does not see a process that stands still, since the kernel answers for it.

## 8. How it is set

```
msqld --data DIR --copies "1=db1.lab@10.0.0.5:6000,2=db2.lab@10.0.0.6:6000,3=db3.lab@10.0.0.7:6000" --copy 1
      --copies-ca ca.crt --copies-cert db1.crt --copies-key db1.key
```

- All three files, or `--copies-plain`. One of them alone, both ways at once, or neither with more than one server is an error that says what to give.
- *Not taken: `--tls-cert` and `--tls-key` as the default.* They are for clients, often from a public authority, and that one would be refused.
- The port is a UDP port, and only for the group.
- The files are not in the data directory, which is copied when a group is made, and each server has its own.
- **From plain to certificates** the servers are restarted one after another with the new options. Those of the two kinds do not hear each other, so the group has no majority for as long as the second of three takes to restart. Both ways at once, to avoid that, is not built.

**How to make the files**, with what is on any machine:

```
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 3650 -subj "/CN=our group" -keyout ca.key -out ca.crt

openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -subj "/CN=db1.lab" -keyout db1.key -out db1.csr
printf "subjectAltName=DNS:db1.lab\nextendedKeyUsage=serverAuth,clientAuth\n" > db1.ext
openssl x509 -req -in db1.csr -CA ca.crt -CAkey ca.key -days 365 -extfile db1.ext -out db1.crt
```

A command of msqld for that is not proposed.

**In the program**: `HrpcLinks::Settings` gets `certificate`, `key` and `authority`, `HrpcLinks::Address` gets `name`, and there are `HrpcLinks::new_certificates()` and `certificates()`. A build without the QUIC library refuses them, as msqld does for `--hrpc-listen quic://`.

**Names of hosts** (GL-c): `1=db1.lab:6000`. The certificate's name is then the host's, and `NAME@` is only for one that is of another name.

- **A name is asked for at each new connection**, in the reactor's pool of threads. So the address of a server may change under a running group. A connection that is there is not touched by that: it ends when its server is gone from the old address, and the next one goes to the new one.
- **If the name is not known, or the answer takes more than a second, the server is looked for where it was the last time.** The group does not need the servers of names to come back after a broken connection. Certificates say that it is the right server, and over plain TCP the first message does. If no address was known yet, it is tried again each 2 seconds at most, and the log says so once.
- **If a name has several addresses, they are tried in turn**, and the one that answered is kept.
- **A server whose own host is a name listens on all its addresses.** Its own name is no help: it may change too, and many systems have it at 127.0.1.1 in `/etc/hosts`, where nobody else can come. Who has no certificate gets nothing there. With `--copies-plain` whoever reaches the port is believed, so there the address has to be said: `--copies-listen ADDRESS` (0.0.0.0 for all). It can be given with certificates too, e.g. behind a translation of addresses.
- A name is of letters, digits, `-`, `_` and dots, and its last part is no number. So `10.0.0.256` is an error and not a name that nobody knows. IPv6 is not built.
- *Not taken: to follow the name all the time and go over to a new address at once.* A connection that works needs no other one, and a wrong answer would cut it.

**One thing in `runtimes` was missing for that.** A UDP socket on all addresses answers from the address that the kernel chooses. A client that asked another one of the same machine (a second address, one that moves between machines) drops such an answer. So a port of QUIC on all addresses now answers from the address that it was asked at (`IP_PKTINFO`, `UdpSocketOptions::local_address`). That is for msqld's `--hrpc-listen quic://0.0.0.0` and HTTP/3 too.

## 9. What is set in QUIC

- **No session tickets, no 0-RTT.** A resumed connection would not look at the certificate again, so one that has ended would go on. What is saved is a millisecond, once for a connection. 0-RTT can be sent again by whoever recorded it.
- **Who connects waits for the other side's word** that it took the certificate (`wait_confirmed`). Then a refusal is an error of TLS with its reason, and not a connection that ends somehow.
- One stream for a link, as now. Large entries go in parts between the others. *Not taken: a stream of its own for large ones.* It would only pay where packets are lost, and the plain way would need the parts all the same.
- The window is 16 MiB and the limit of a message HRPC's largest, as with TCP.
- A change of the certificate needed one thing of `runtimes`: a server of QUIC that takes another `TlsContext` while it runs (`QuicServer::set_tls()`). Connections keep the one that they began with.

## 10. Laws and steps

- **GL1. Nothing is said to anybody, and nothing taken, before he has shown a certificate** of the group's authority with the name of the number that he is called by, or calls himself.
- **GL2. A number that is not in the list is nobody.** When it is taken out, or its name there changes, the connection to it ends. The one from it ends with the next thing it says, and that is not taken.
- **GL3. Two servers that are both there and reach each other are connected** after at most the silence and about 5 s more, however they lost each other. A try to a server that is not there lasts up to 3 s, since nobody says that a UDP port is closed.
- **GL4. New files never end a connection**, and wrong ones change nothing.
- **GL5. Everything that holds for plain links holds for these.** The same tests run over both.

| Step | | Tests |
|---|---|---|
| **GL-a**, built | `HrpcLinks` over QUIC, names, the secret, the silence; `TCP_USER_TIMEOUT` for plain ones | `links_test.cpp` over both; every wrong certificate there is: none, another authority's, ended, not yet valid, for servers only, another member's, one with `*`; a proxy between two servers that reads, changes and repeats packets; SIGKILL, SIGSTOP and a cut network |
| **GL-b**, built | msqld: the options, the checks at a start, SIGHUP, `certificate_until`, the daily line | `msqld.copies.certificates`, all of `msqld.copies` once more; `msqld.copies.renewed`: each start that is refused, certificates and the authority changed under load, a certificate of some seconds, a server that calls itself something else |
| **GL-c**, built | names of hosts, `--copies-listen`, a port on all addresses that answers from the one it was asked at | `links_test.cpp`, "names of hosts", over both: a name that is not known for a while, an address that changes, several addresses, a server of names that is gone or says nothing, a name of another server. `msqld.copies.named`: servers that move while clients write, asked to stop or killed |

The numbers of a COMMIT with both kinds of links are in section 6.

## 11. Questions

All decided as proposed (user, 2027-01-01).

| | | Proposed |
|---|---|---|
| **QL1** | By which way: QUIC only, or TLS over TCP too? | QUIC only. Where no UDP goes, the plain one in a tunnel |
| **QL2** | Is a certificate bound to one server? | Yes, by its name in the list |
| **QL3** | Is a connection cut when a certificate ends? | No. It is said from 30 days before |
| **QL4** | Files of its own for the group, or msqld's `--tls-*`? | Of its own, and no default |
| **QL5** | Names of hosts, GL-c? | Yes, as the last step |
