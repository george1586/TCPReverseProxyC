#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define PORT "3490"
#define MAX_EVENTS 10
#define MAX_CLIENTS 100
#define MAX_SERVERS 100

struct client {
  int server;
  int fd;
} clients[MAX_CLIENTS];

int nclients = 0;
int nservers = 0;

struct servers {
  int fd;
  int connections;
} servers[MAX_SERVERS];

int is_server(int fd) {
  for (int i = 0; i < nservers; i++)
    if (servers[i].fd == fd)
      return 1;
  return 0;
}

int find_server(int fd) {
  for (int i = 0; i < nservers; i++)
    if (servers[i].fd == fd)
      return i;
  return -1;
}

void remove_server(int fd) {
  for (int i = 0; i < nservers; i++) {
    if (servers[i].fd == fd) {
      servers[i] = servers[--nservers];
      return;
    }
  }
}

int leastConnection(void) {
  int best = MAX_CLIENTS;
  int rez = -1;
  for (int i = 0; i < nservers; ++i) {
    if (servers[i].connections < best) {
      best = servers[i].connections;
      rez = servers[i].fd;
    }
  }
  return rez;
}

int send_server(int fd, const char *buf, size_t len) {
  while (len > 0) {
    ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
    if (n == -1) {
      if (errno == EINTR)
        continue;
      perror("send");
    }
    buf += n;
    len -= n;
  }
  return 0;
}

void add_client(int fd) {
  if (nclients >= MAX_CLIENTS)
    return;
  int sfd = leastConnection();
  int idx = find_server(sfd);
  if (idx == -1)
    return;
  clients[nclients].fd = fd;
  clients[nclients].server = sfd;
  servers[idx].connections++;
  nclients++;
}

void remove_client(int fd) {
  for (int i = 0; i < nclients; i++) {
    if (clients[i].fd == fd) {
      int idx = find_server(clients[i].server);
      if (idx != -1)
        servers[idx].connections--;
      clients[i] = clients[--nclients];
      return;
    }
  }
}

int setnonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags == -1)
    return -1;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void do_use_fd(int fd) {
  char buf[512];
  int from_server = is_server(fd);

  while (1) {
    ssize_t count = read(fd, buf, sizeof(buf));
    if (count == -1) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      perror("read");
      count = 0;
    }
    if (count == 0) {
      printf("%s on fd %d disconnected\n", from_server ? "Server" : "Client",
             fd);
      if (from_server)
        remove_server(fd);
      else
        remove_client(fd);
      close(fd);
      break;
    }

    if (from_server) {
      printf("Server %d: %.*s", fd, (int)count, buf);
      for (int i = 0; i < nclients; i++) /* server -> its clients */
        if (clients[i].server == fd)
          send_server(clients[i].fd, buf, count);
    } else {
      printf("Client %d: %.*s", fd, (int)count, buf);
      for (int i = 0; i < nclients; i++) { /* client -> its server */
        if (clients[i].fd == fd) {
          send_server(clients[i].server, buf, count);
          break;
        }
      }
    }
    fflush(stdout);
  }
}

void do_use_stdin(int epollfd) {
  char line[512];
  ssize_t count = read(STDIN_FILENO, line, sizeof(line));
  if (count <= 0) {
    epoll_ctl(epollfd, EPOLL_CTL_DEL, STDIN_FILENO, NULL);
    printf("(keyboard input closed, still serving clients)\n");
    return;
  }
  for (int i = 0; i < nclients; i++) {
    if (write(clients[i].fd, line, count) == -1)
      perror("write");
  }
  printf("(sent to %d client%s)\n", nclients, nclients == 1 ? "" : "s");
}

void *get_in_addr(struct sockaddr *sa) {
  if (sa->sa_family == AF_INET) {
    return &(((struct sockaddr_in *)sa)->sin_addr);
  }
  return &(((struct sockaddr_in6 *)sa)->sin6_addr);
}

int main(void) {
  std::string connPort[] = {"3491", "3492", "3493"};
  struct addrinfo hint, *res, *rp;
  struct sockaddr_storage their_addr;
  struct epoll_event ev, events[MAX_EVENTS];
  socklen_t addr_size;
  char addr_s[INET6_ADDRSTRLEN];
  int s = -1, new_fd, epollfd, status, yes = 1, cons = -1;
  memset(&hint, 0, sizeof(hint));
  hint.ai_family = AF_UNSPEC;
  hint.ai_socktype = SOCK_STREAM;

  if ((status = getaddrinfo(NULL, PORT, &hint, &res)) != 0) {
    fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(status));
    exit(EXIT_FAILURE);
  }
  for (rp = res; rp != NULL; rp = rp->ai_next) {
    s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
    if (s == -1) {
      perror("socket");
      continue;
    }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    if (bind(s, rp->ai_addr, rp->ai_addrlen) == 0)
      break;
    perror("bind");
    close(s);
  }
  if (rp == NULL) {
    fprintf(stderr, "failed to bind\n");
    exit(EXIT_FAILURE);
  }
  freeaddrinfo(res);

  if (listen(s, 5) == -1) {
    perror("listen");
    exit(EXIT_FAILURE);
  }

  epollfd = epoll_create1(0);
  if (epollfd == -1) {
    perror("epoll_create1");
    exit(EXIT_FAILURE);
  }

  ev.events = EPOLLIN;
  ev.data.fd = s;

  if (epoll_ctl(epollfd, EPOLL_CTL_ADD, s, &ev) == -1) {
    perror("epoll_ctl: listen_sock");
    exit(EXIT_FAILURE);
  }

  ev.events = EPOLLIN;
  ev.data.fd = STDIN_FILENO;
  if (epoll_ctl(epollfd, EPOLL_CTL_ADD, STDIN_FILENO, &ev) == -1) {
    perror("epoll_ctl: stdin");
    exit(EXIT_FAILURE);
  }

  printf("Server listening on port %s. Type a message to send it to all "
         "clients.\n",
         PORT);
  //----------------FROM HERE WE TRY TO CLIENT TO THE
  // SERVERS-----------------------------

  for (size_t i = 0; i < sizeof(connPort) / sizeof(connPort[0]); ++i) {
    if ((status = getaddrinfo(NULL, connPort[i].c_str(), &hint, &res)) != 0) {
      fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(status));
      continue;
    }

    cons = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
      cons = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
      if (cons == -1) {
        perror("socket");
        continue;
      }
      inet_ntop(rp->ai_family, get_in_addr(rp->ai_addr), addr_s,
                sizeof(addr_s));
      printf("Attempting connection to %s:%s\n", addr_s, connPort[i].c_str());
      if (connect(cons, rp->ai_addr, rp->ai_addrlen) == -1) {
        perror("client: connect");
        close(cons);
        cons = -1;
        continue;
      }
      break; /* connected */
    }
    freeaddrinfo(res);

    if (cons == -1) {
      fprintf(stderr, "client: failed to connect to port %s\n",
              connPort[i].c_str());
      continue;
    }

    if (setnonblocking(cons) == -1) {
      perror("setnonblocking");
      close(cons);
      continue;
    }

    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = cons;
    if (epoll_ctl(epollfd, EPOLL_CTL_ADD, cons, &ev) == -1) {
      perror("epoll_ctl: conn_sock");
      close(cons);
      continue;
    }

    servers[nservers++].fd = cons; /* remember it so we can write to it later */
    printf("Connected to server on port %s (fd %d)\n", connPort[i].c_str(),
           cons);
  }

  if (nservers == 0) {
    fprintf(stderr, "no backend servers available\n");
    exit(EXIT_FAILURE);
  }

  while (1) {
    int nfds = epoll_wait(epollfd, events, MAX_EVENTS, -1);
    if (nfds == -1) {
      if (errno == EINTR)
        continue;
      perror("epoll_wait");
      exit(EXIT_FAILURE);
    }

    for (int i = 0; i < nfds; i++) {
      int fd = events[i].data.fd;
      // printf("fd este %d, nfds este %d",fd,nfds);

      if (fd == s) {
        addr_size = sizeof their_addr;
        new_fd = accept(s, (struct sockaddr *)&their_addr, &addr_size);
        if (new_fd == -1) {
          perror("accept");
          continue;
        }
        if (setnonblocking(new_fd) == -1) {
          perror("setnonblocking");
          close(new_fd);
          continue;
        }
        ev.events = EPOLLIN | EPOLLET;
        ev.data.fd = new_fd;
        if (epoll_ctl(epollfd, EPOLL_CTL_ADD, new_fd, &ev) == -1) {
          perror("epoll_ctl: conn_sock");
          close(new_fd);
          continue;
        }
        add_client(new_fd);
        printf("New client on fd %d (%d connected)\n", new_fd, nclients);

      } else if (fd == STDIN_FILENO) { /* operator typed something */
        do_use_stdin(epollfd);

      } else { /* a client sent something */
        do_use_fd(fd);
      }
    }
  }
}