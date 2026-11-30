/*
Questions to answer at top of server.c:
(You should not need to change client.c)
Understanding the Client:
1. How is the client sending data to the server? What protocol?
   The client creates a socket with socket(AF_INET, SOCK_STREAM, 0), connects
   to 127.0.0.1:8001 with connect(), and sends data with write(). SOCK_STREAM
   over AF_INET means TCP over IPv4 (a reliable, connection-oriented byte
   stream).

2. What data is the client sending to the server?
   It sends 5 messages ("Hello", "Apple", "Car", "Green", "Dog"), one per
   second. Each message is copied into a BUF_SIZE (1024 byte) buffer with
   strncpy (which pads the rest with NULs), and the whole 1024-byte buffer is
   written, so every message is a fixed-size 1024-byte chunk containing a
   NUL-terminated string.

Understanding the Server:
1. Explain the argument that the `run_acceptor` thread is passed as an argument.
   It receives a pointer to a `struct acceptor_args` (as void *) created in
   main(). It holds:
     - run: an atomic_bool stop flag. main() sets it to false to tell the
       acceptor to stop accepting clients and shut down.
     - list_handle: pointer to the shared list (last node + count) where
       received messages are stored.
     - list_lock: pointer to the mutex protecting that shared list.
   The acceptor passes list_handle and list_lock on to each client thread.

2. How are received messages stored?
   In a singly linked list. Each message is copied into a malloc'd
   BUF_SIZE buffer pointed to by a new list_node's `data`. add_to_list()
   appends the node after list_handle->last, moves `last` to it, and
   increments `count`. The list head lives on main()'s stack.

3. What does `main()` do with the received messages?
   After enough messages have arrived, main() stops the acceptor thread (which
   stops the client threads), checks that count == MAX_CLIENTS *
   NUM_MSG_PER_CLIENT, then calls collect_all(), which walks the list, prints
   each message ("Collected: ..."), and frees each node and its data. It then
   checks that the number collected equals the count and destroys the mutex.

4. How are threads used in this sample code?
   - The main thread starts the acceptor thread, waits for all messages, then
     signals shutdown and joins it.
   - One acceptor thread listens on the server socket and accepts up to
     MAX_CLIENTS connections.
   - For every accepted client, the acceptor starts one client thread
     (run_client) that reads that client's messages and appends them to the
     shared list under the mutex.
   Stopping is done cooperatively with the atomic `run` flags, and threads are
   joined for clean shutdown.

Explain the use of non-blocking sockets in this lab.
How are sockets made non-blocking?
   With set_non_blocking(): fcntl(fd, F_GETFL) reads the current flags, and
   fcntl(fd, F_SETFL, flags | O_NONBLOCK) sets the O_NONBLOCK flag.

What sockets are made non-blocking?
   The listening (server) socket `sfd` in run_acceptor(), and each accepted
   client socket `cfd` in run_client().

Why are these sockets made non-blocking? What purpose does it serve?
   accept() and read() normally block until a connection / data arrives. A
   thread stuck in them could never check its `run` flag, so it could not be
   stopped cleanly (e.g. if fewer clients connect than MAX_CLIENTS, accept()
   would block forever and pthread_join would hang). With O_NONBLOCK they
   return immediately with EAGAIN/EWOULDBLOCK when nothing is ready, so each
   loop can keep re-checking its `run` flag and exit promptly on shutdown.
   (The cost is busy-waiting/polling.)
*/

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#define BUF_SIZE 1024
#define PORT 8001
#define LISTEN_BACKLOG 32
#define MAX_CLIENTS 4
#define NUM_MSG_PER_CLIENT 5

#define handle_error(msg)                                                      \
  do {                                                                         \
    perror(msg);                                                               \
    exit(EXIT_FAILURE);                                                        \
  } while (0)

struct list_node {
  struct list_node *next;
  void *data;
};

struct list_handle {
  struct list_node *last;
  volatile uint32_t count;
};

struct client_args {
  atomic_bool run;

  int cfd;
  struct list_handle *list_handle;
  pthread_mutex_t *list_lock;
};

struct acceptor_args {
  atomic_bool run;

  struct list_handle *list_handle;
  pthread_mutex_t *list_lock;
};

int init_server_socket() {
  struct sockaddr_in addr;

  int sfd = socket(AF_INET, SOCK_STREAM, 0);
  if (sfd == -1) {
    handle_error("socket");
  }

  memset(&addr, 0, sizeof(struct sockaddr_in));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(PORT);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);

  if (bind(sfd, (struct sockaddr *)&addr, sizeof(struct sockaddr_in)) == -1) {
    handle_error("bind");
  }

  if (listen(sfd, LISTEN_BACKLOG) == -1) {
    handle_error("listen");
  }

  return sfd;
}

// Set a file descriptor to non-blocking mode
void set_non_blocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags == -1) {
    perror("fcntl F_GETFL");
    exit(EXIT_FAILURE);
  }
  if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
    perror("fcntl F_SETFL");
    exit(EXIT_FAILURE);
  }
}

void add_to_list(struct list_handle *list_handle, struct list_node *new_node) {
  struct list_node *last_node = list_handle->last;
  last_node->next = new_node;
  list_handle->last = last_node->next;
  list_handle->count++;
}

int collect_all(struct list_node head) {
  struct list_node *node = head.next; // get first node after head
  uint32_t total = 0;

  while (node != NULL) {
    printf("Collected: %s\n", (char *)node->data);
    total++;

    // Free node and advance to next item
    struct list_node *next = node->next;
    free(node->data);
    free(node);
    node = next;
  }

  return total;
}

static void *run_client(void *args) {
  struct client_args *cargs = (struct client_args *)args;
  int cfd = cargs->cfd;
  set_non_blocking(cfd);

  char msg_buf[BUF_SIZE];

  while (cargs->run) {
    ssize_t bytes_read = read(cfd, &msg_buf, BUF_SIZE);
    if (bytes_read == -1) {
      if (!(errno == EAGAIN || errno == EWOULDBLOCK)) {
        perror("Problem reading from socket!\n");
        break;
      }
    } else if (bytes_read > 0) {
      // Create node with data
      struct list_node *new_node = malloc(sizeof(struct list_node));
      new_node->next = NULL;
      new_node->data = malloc(BUF_SIZE);
      memcpy(new_node->data, msg_buf, BUF_SIZE);

      struct list_handle *list_handle = cargs->list_handle;
      pthread_mutex_lock(cargs->list_lock);
      add_to_list(list_handle, new_node);
      pthread_mutex_unlock(cargs->list_lock);
    }
  }

  if (close(cfd) == -1) {
    perror("client thread close");
  }
  return NULL;
}

static void *run_acceptor(void *args) {
  int sfd = init_server_socket();
  set_non_blocking(sfd);

  struct acceptor_args *aargs = (struct acceptor_args *)args;
  pthread_t threads[MAX_CLIENTS];
  struct client_args client_args[MAX_CLIENTS];

  printf("Accepting clients...\n");

  uint16_t num_clients = 0;
  while (aargs->run) {
    if (num_clients < MAX_CLIENTS) {
      int cfd = accept(sfd, NULL, NULL);
      if (cfd == -1) {
        if (!(errno == EAGAIN || errno == EWOULDBLOCK)) {
          handle_error("accept");
        }
      } else {
        printf("Client connected!\n");

        client_args[num_clients].cfd = cfd;
        client_args[num_clients].run = true;
        client_args[num_clients].list_handle = aargs->list_handle;
        client_args[num_clients].list_lock = aargs->list_lock;

        if (pthread_create(&threads[num_clients], NULL, run_client,
                           &client_args[num_clients]) != 0) {
          perror("pthread_create");
          close(cfd);
        } else {
          num_clients++;
        }
      }
    }
  }

  printf("Not accepting any more clients!\n");

  // Shutdown and cleanup
  for (int i = 0; i < num_clients; i++) {
    client_args[i].run = false;       // tell the client thread to stop
    // Wait for the client thread; it closes its own socket before returning
    pthread_join(threads[i], NULL);
  }

  if (close(sfd) == -1) {
    perror("closing server socket");
  }
  return NULL;
}

int main() {
  pthread_mutex_t list_mutex;
  pthread_mutex_init(&list_mutex, NULL);

  // List to store received messages
  // - Do not free list head (not dynamically allocated)
  struct list_node head = {NULL, NULL};
  struct list_node *last = &head;
  struct list_handle list_handle = {
      .last = &head,
      .count = 0,
  };

  pthread_t acceptor_thread;
  struct acceptor_args aargs = {
      .run = true,
      .list_handle = &list_handle,
      .list_lock = &list_mutex,
  };
  pthread_create(&acceptor_thread, NULL, run_acceptor, &aargs);

  // Wait until enough messages are received (busy wait, reading the count
  // under the mutex to avoid a data race)
  while (true) {
    pthread_mutex_lock(&list_mutex);
    uint32_t count = list_handle.count;
    pthread_mutex_unlock(&list_mutex);
    if (count >= MAX_CLIENTS * NUM_MSG_PER_CLIENT) {
      break;
    }
    usleep(1000); // avoid burning a full CPU core
  }

  aargs.run = false;
  pthread_join(acceptor_thread, NULL);

  if (list_handle.count != MAX_CLIENTS * NUM_MSG_PER_CLIENT) {
    printf("Not enough messages were received!\n");
    return 1;
  }

  int collected = collect_all(head);
  printf("Collected: %d\n", collected);
  if (collected != list_handle.count) {
    printf("Not all messages were collected!\n");
    return 1;
  } else {
    printf("All messages were collected!\n");
  }

  pthread_mutex_destroy(&list_mutex);

  return 0;
}
