#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ADDR_BITS 32
#define PAGE_SIZE_BITS 12
const int VPN_BITS = ADDR_BITS - PAGE_SIZE_BITS;

enum strategy_t { OPT, FIFO, CLOCK, LRU, RANDOM };

struct cmdline_args_t {
  FILE *input_file;
  int num_frames;
  enum strategy_t strategy;
  bool verbose;
} cmdline_args;

struct cmdline_args_t extract_cmdline_args(int argc, char *argv[]) {
  struct cmdline_args_t args;
  if (argc == 5) {
    assert(strcmp(argv[argc - 1], "-verbose") == 0 &&
           "-verbose should be the last argument passed, if it is present");
    args.verbose = true;
  } else {
    args.verbose = false;
  }

  if (argc != 4 && argc != 5) {
    fprintf(stderr, "Usage: ./frames <tracefile> <number of frames> "
                    "<replacement policy> [-verbose]\n");
    exit(1);
  }

  char *filename = argv[1];
  char *num_frames_str = argv[2];
  char *strat_str = argv[3];

  args.input_file = fopen(filename, "r");
  if (!args.input_file) {
    perror("Opening trace file");
    exit(1);
  }

  char *end;
  long res = strtol(num_frames_str, &end, 10);
  if (res == LONG_MIN || res == LONG_MAX) {
    perror("Number of frames");
    exit(1);
  }
  if (res <= 0 || res > 1000) {
    fprintf(stderr, "The number of pages should be in range [1, 1000]\n");
    exit(1);
  }
  if (end[0] != '\0' || num_frames_str[0] == '\0') {
    fprintf(stderr, "Invalid number of page frames\n");
    exit(1);
  }
  args.num_frames = res;

  if (strcmp(strat_str, "OPT") == 0) {
    args.strategy = OPT;
  } else if (strcmp(strat_str, "FIFO") == 0) {
    args.strategy = FIFO;
  } else if (strcmp(strat_str, "CLOCK") == 0) {
    args.strategy = CLOCK;
  } else if (strcmp(strat_str, "LRU") == 0) {
    args.strategy = LRU;
  } else if (strcmp(strat_str, "RANDOM") == 0) {
    args.strategy = RANDOM;
  } else {
    fprintf(stderr, "Unrecognized page replacement strategy\n");
    exit(1);
  }

  return args;
}

struct memory_op {
  int page_num;
  enum { READ, WRITE } type;
};

struct condensed_memory_op {
  int page_num;
  bool read;
  bool write;
};

struct memory_op get_next_access(FILE *file) {
  struct memory_op op;
  char access_type;
  unsigned virtual_addr;
  if (EOF == fscanf(file, "%x %c", &virtual_addr, &access_type)) {
    if (errno) {
      perror("Reading trace file");
      exit(1);
    }
    op.page_num = -1;
    return op;
  }

  op.page_num = virtual_addr >> PAGE_SIZE_BITS;
  switch (access_type) {
  case 'R':
    op.type = READ;
    break;
  case 'W':
    op.type = WRITE;
    break;
  default:
    fprintf(stderr, "Unknown memory access type %c\n", access_type);
    exit(1);
  }
  return op;
}

const int INIT_SIZE = 20;
struct memory_op *get_all_accesses(FILE *file, int *size) {
  int capacity = INIT_SIZE;
  struct memory_op *mem_accesses = malloc(capacity * sizeof(struct memory_op));
  *size = 0;

  while (true) {
    struct memory_op op = get_next_access(file);
    if (op.page_num == -1) { // File finished
      break;
    }

    if (*size == capacity) {
      capacity *= 2;
      mem_accesses = realloc(mem_accesses, capacity * sizeof(*mem_accesses));
      if (!mem_accesses) {
        perror("Inputting trace file");
      }
    }

    mem_accesses[*size] = op;
    *size += 1;
  }

  return mem_accesses;
}

struct condensed_memory_op *condense_accesses(struct memory_op *mem_accesses,
                                              int num_accesses,
                                              int *num_condensed_accesses) {
  struct condensed_memory_op *ops =
      malloc(num_accesses * sizeof(struct condensed_memory_op));

  int idx = 0;

  int page_num = mem_accesses[0].page_num;
  bool read = mem_accesses[0].type == READ;
  bool write = mem_accesses[0].type == WRITE;
  for (int i = 1; i < num_accesses + 1; i++) {
    if (i == num_accesses || mem_accesses[i].page_num != page_num) {
      ops[idx++] = (struct condensed_memory_op){
          .page_num = page_num, .read = read, .write = write};

      if (i == num_accesses) {
        break;
      }

      page_num = mem_accesses[i].page_num;
      read = mem_accesses[i].type == READ;
      write = mem_accesses[i].type == WRITE;
    } else {
      read = read || mem_accesses[i].type == READ;
      write = write || mem_accesses[i].type == WRITE;
    }
  }

  *num_condensed_accesses = idx;
  return realloc(ops,
                 *num_condensed_accesses * sizeof(struct condensed_memory_op));
}

struct ost_node; // Forward declaration for Order-Statistic Tree (Augmented BST)

struct page_table_entry {
  int page_num;
  int frame_num;
  bool valid;
  bool dirty;
  bool use;    // For CLOCK
  int used_at; // FOR LRU
  struct ost_node *ost_entry; // Backpointer to node in Order-Statistic Tree for O(1) lookup
};

struct page_table_entry *page_table;
int next_free_frame = 0;

struct {
  int mem_accesses; // Memory accesses
  int num_misses;   // Number of Page Faults
  int num_writes;   // Number of writes to the disk
  int num_drops;    // Number of drops
} stats;

void print_stats() {
  printf("Number of memory accesses: %d\n", stats.mem_accesses);
  printf("Number of misses: %d\n", stats.num_misses);
  printf("Number of writes: %d\n", stats.num_writes);
  printf("Number of drops: %d\n", stats.num_drops);
}

// Trying to store results of future uses in the page table itself. This will
// help keep track of till which index in the mem_accesses list have we looked.
int counted_till = -1;

// Assuming this doesn't overflow. This is realistic since >1e9 memory accesses
// would take a long time to simulate
int access_num = 0;
void count_access(struct page_table_entry *pte, int access_idx) {
  pte->use = 1;
  pte->used_at = access_num++;
}

struct condensed_memory_op *condensed_mem_accesses;
int num_condensed_accesses;
int curr_access;

struct page_table_entry **frame_list;
int fifo_pos = 0;

struct page_table_entry *evict_page_fifo(struct page_table_entry *new_page) {
  struct page_table_entry *ret = frame_list[fifo_pos];
  frame_list[fifo_pos] = new_page;
  fifo_pos = (fifo_pos + 1) % cmdline_args.num_frames;
  return ret;
}

int max(int a, int b) { return a >= b ? a : b; }

struct page_table_entry *evict_page_opt(struct page_table_entry *new_page) {
  // Initially missing_frame = 0 ^ 1 ^ 2 ^ ... ^ (num_frames - 1)
  // For each frame i accessed we do missing_frame ^= i
  // When (num_frames - 1) frames are accessed, missing_frame would contain
  // index of the frame which wasn't accessed

  int missing_frame = 0;
  for (int i = 0; i < cmdline_args.num_frames; i++) {
    missing_frame ^= i;
  }

  bool accessed[cmdline_args.num_frames];
  memset(accessed, 0, sizeof(accessed));

  int num_frames_accessed = 0;

  for (int i = curr_access; i < num_condensed_accesses; i++) {
    if (num_frames_accessed == cmdline_args.num_frames - 1) {
      struct page_table_entry *ret = frame_list[missing_frame];
      frame_list[missing_frame] = new_page;
      return ret;
    }

    struct page_table_entry *pte =
        &page_table[condensed_mem_accesses[i].page_num];
    if (pte->valid && !accessed[pte->frame_num]) {
      num_frames_accessed++;
      missing_frame ^= pte->frame_num;
      accessed[pte->frame_num] = true;
    }
  }

  // There are more than one frames which aren't accessed anywhere in the
  // future, so we'll evict the one with minimum frame number
  counted_till = cmdline_args.num_frames - 1;
  for (int i = 0; i < cmdline_args.num_frames; i++) {
    if (!accessed[i]) {
      struct page_table_entry *ret = frame_list[i];
      frame_list[i] = new_page;
      return ret;
    }
  }

  assert(0 && "The code should never reach here");
}

int clock_hand = 0;
struct page_table_entry *evict_page_clock(struct page_table_entry *new_page) {
  int begin = clock_hand;
  do {
    if (frame_list[clock_hand]->use) {
      frame_list[clock_hand]->use = false;
      clock_hand = (clock_hand + 1) % cmdline_args.num_frames;
      continue;
    }

    struct page_table_entry *ret = frame_list[clock_hand];
    frame_list[clock_hand] = new_page;
    new_page->use = true;
    clock_hand = (clock_hand + 1) % cmdline_args.num_frames;
    return ret;
  } while (begin != clock_hand);

  // begin == clock_hand ^ all pages had use bit set
  struct page_table_entry *ret = frame_list[clock_hand];
  frame_list[clock_hand] = new_page;
  new_page->use = true;
  clock_hand = (clock_hand + 1) % cmdline_args.num_frames;
  return ret;
}

// ============================================================================
// Order-Statistic Tree (Augmented BST) for O(log n) LRU Eviction & Rank Queries
//
// In virtual memory research (e.g. Mattson's stack algorithm / reuse distance),
// an Order-Statistic Tree is used because augmenting each node with `subtree_size`
// allows computing both:
//   1. O(log n) Minimum Extraction (Eviction of the oldest page / Rank 1)
//   2. O(log n) Stack Distance Queries (finding the exact depth/rank of any page)
// ============================================================================
struct ost_node {
  int key;                      // Timestamp: pte->used_at
  struct page_table_entry *pte; // Back-pointer to page table entry
  int size;                     // Size of subtree rooted here (for order statistics / rank)
  struct ost_node *left;
  struct ost_node *right;
  struct ost_node *parent;
};

static struct ost_node *ost_root = NULL;

static inline int ost_size(struct ost_node *node) {
  return node ? node->size : 0;
}

static inline void ost_update_size(struct ost_node *node) {
  if (node) {
    node->size = 1 + ost_size(node->left) + ost_size(node->right);
  }
}

// Fix up subtree sizes along the ancestor path to root: O(log n)
static void ost_fixup_sizes(struct ost_node *node) {
  while (node != NULL) {
    ost_update_size(node);
    node = node->parent;
  }
}

// Find minimum element in tree (Rank 1 / oldest page) in O(log n)
static struct ost_node *ost_find_min(struct ost_node *node) {
  if (!node) return NULL;
  while (node->left != NULL) {
    node = node->left;
  }
  return node;
}

// Insert (key, pte) into the Order-Statistic Tree: O(log n)
static struct ost_node *ost_insert(struct ost_node **root, int key, struct page_table_entry *pte) {
  struct ost_node *new_node = malloc(sizeof(struct ost_node));
  new_node->key = key;
  new_node->pte = pte;
  new_node->size = 1;
  new_node->left = new_node->right = new_node->parent = NULL;
  pte->ost_entry = new_node;

  if (*root == NULL) {
    *root = new_node;
    return new_node;
  }

  struct ost_node *curr = *root;
  struct ost_node *p = NULL;
  while (curr != NULL) {
    p = curr;
    if (key < curr->key) {
      curr = curr->left;
    } else {
      curr = curr->right;
    }
  }

  new_node->parent = p;
  if (key < p->key) {
    p->left = new_node;
  } else {
    p->right = new_node;
  }

  ost_fixup_sizes(p);
  return new_node;
}

// Delete a specific node from Order-Statistic Tree: O(log n)
static void ost_delete_node(struct ost_node **root, struct ost_node *z) {
  if (!z) return;

  struct ost_node *y; // Node to splice out
  struct ost_node *x; // Child of y
  struct ost_node *fix_start;

  if (z->left == NULL || z->right == NULL) {
    y = z;
  } else {
    // 2 children: find successor
    y = z->right;
    while (y->left != NULL) {
      y = y->left;
    }
  }

  if (y->left != NULL) {
    x = y->left;
  } else {
    x = y->right;
  }

  if (x != NULL) {
    x->parent = y->parent;
  }

  if (y->parent == NULL) {
    *root = x;
  } else if (y == y->parent->left) {
    y->parent->left = x;
  } else {
    y->parent->right = x;
  }

  fix_start = y->parent;

  if (y != z) {
    z->key = y->key;
    z->pte = y->pte;
    z->pte->ost_entry = z;
    if (fix_start == z) {
      fix_start = z;
    }
  }

  ost_fixup_sizes(fix_start);
  free(y);
}

// Compute the 1-based rank / stack distance of a page in O(log n)
// Returns rank in [1, num_frames] where 1 is the least recently used
int ost_get_rank(int key) {
  int rank = 0;
  struct ost_node *curr = ost_root;
  while (curr != NULL) {
    if (key == curr->key) {
      return rank + ost_size(curr->left) + 1;
    } else if (key < curr->key) {
      curr = curr->left;
    } else {
      rank += ost_size(curr->left) + 1;
      curr = curr->right;
    }
  }
  return rank;
}

// Update a page's timestamp in the Order-Statistic Tree: O(log n)
void ost_touch_page(struct page_table_entry *pte, int new_timestamp) {
  if (pte->ost_entry != NULL) {
    ost_delete_node(&ost_root, pte->ost_entry);
    pte->ost_entry = NULL;
  }
  ost_insert(&ost_root, new_timestamp, pte);
}

// O(log n) LRU Eviction via Order-Statistic Tree (Augmented BST)
struct page_table_entry *evict_page_lru_improved(struct page_table_entry *new_page) {
  // Find minimum node (Rank 1 / oldest used_at) in O(log n)
  struct ost_node *victim_node = ost_find_min(ost_root);
  assert(victim_node != NULL && "OST must contain resident pages during eviction");

  struct page_table_entry *ret = victim_node->pte;
  int frame_idx = ret->frame_num;

  // Splice out victim from tree: O(log n)
  ost_delete_node(&ost_root, victim_node);
  ret->ost_entry = NULL;

  // Insert incoming page into tree: O(log n)
  ost_insert(&ost_root, new_page->used_at, new_page);

  // Update frame slot
  frame_list[frame_idx] = new_page;
  return ret;
}

// Default LRU implementation: O(F) linear scan
// Kept active by default for cache-line spatial locality benchmarking.
struct page_table_entry *evict_page_lru(struct page_table_entry *new_page) {
  int min_used_at = frame_list[0]->used_at;
  int min_index = 0;
  for (int i = 1; i < cmdline_args.num_frames; i++) {
    if (frame_list[i]->used_at < min_used_at) {
      min_used_at = frame_list[i]->used_at;
      min_index = i;
    }
  }
  struct page_table_entry *ret = frame_list[min_index];
  frame_list[min_index] = new_page;
  return ret;
}

struct page_table_entry *evict_page_random(struct page_table_entry *new_page) {
  int frame_num = rand() % cmdline_args.num_frames;
  struct page_table_entry *ret = frame_list[frame_num];
  frame_list[frame_num] = new_page; // Fixed: added semicolon
  return ret;
}

struct page_table_entry *get_page_evict(struct page_table_entry *new_page) {
  switch (cmdline_args.strategy) {
  case OPT:
    return evict_page_opt(new_page);
  case FIFO:
    return evict_page_fifo(new_page);
  case CLOCK:
    return evict_page_clock(new_page);
  case LRU:
    return evict_page_lru(new_page);
  case RANDOM:
    return evict_page_random(new_page);
  }
  fprintf(stderr, "Unrecognized strategy\n");
  exit(1);
}

void print_verbose(int written_page, int read_page, bool dirty) {
  if (!cmdline_args.verbose)
    return;
  if (dirty) {
    printf("Page 0x%05x was read from disk, page 0x%05x was written to the "
           "disk.\n",
           read_page, written_page);
  } else {
    printf(
        "Page 0x%05x was read from disk, page 0x%05x was dropped (it was not "
        "dirty).\n",
        read_page, written_page);
  }
}

void get_page_from_disk(struct page_table_entry *pte) {
  stats.num_misses++;

  if (next_free_frame < cmdline_args.num_frames) {
    pte->frame_num = next_free_frame++;
  } else {
    // Need to evict
    struct page_table_entry *pte_evict = get_page_evict(pte);
    assert(pte_evict->valid &&
           "Page to evict must be in memory in the first place");
    pte_evict->valid = false;
    if (pte_evict->dirty) {
      stats.num_writes++;
    } else {
      stats.num_drops++;
    }
    pte->frame_num = pte_evict->frame_num;
    print_verbose(pte_evict->page_num, pte->page_num, pte_evict->dirty);
  }

  frame_list[pte->frame_num] = pte;
  pte->dirty = false;
  pte->valid = true;
}

void perform_read(struct page_table_entry *pte) {
  if (pte->valid) {
    return;
  }

  // Translation not valid, need to bring page from disk.
  get_page_from_disk(pte);
  perform_read(pte);
}

void perform_write(struct page_table_entry *pte) {
  if (pte->valid) {
    pte->dirty = true;
    return;
  }

  // Translation not valid, need to bring page from disk.
  get_page_from_disk(pte);
  perform_write(pte);
}

void perform_op(struct condensed_memory_op op, int access_idx) {
  assert(op.page_num < (1 << VPN_BITS) && op.page_num >= 0 &&
         "Virtual Page Number must fit into the bits reserved for it");

  struct page_table_entry *pte = &page_table[op.page_num];
  count_access(pte, access_idx);
  pte->page_num = op.page_num;
  if (op.read) {
    perform_read(pte);
  }
  if (op.write) {
    perform_write(pte);
  }
}

void init() {
  srand(5635);
  frame_list =
      malloc(cmdline_args.num_frames * sizeof(struct page_table_entry *));
  page_table = malloc((1 << VPN_BITS) * sizeof(struct page_table_entry));
  memset(page_table, 0, (1 << VPN_BITS) * sizeof(struct page_table_entry));
}

void cleanup() {
  free(frame_list);
  free(page_table);
  if (fclose(cmdline_args.input_file)) {
    perror("fclose");
  }
}

int main(int argc, char *argv[]) {
  cmdline_args = extract_cmdline_args(argc, argv);

  init();

  int num_accesses = 0;
  struct memory_op *mem_accesses =
      get_all_accesses(cmdline_args.input_file, &num_accesses);
  stats.mem_accesses = num_accesses;

  num_condensed_accesses = 0;
  condensed_mem_accesses =
      condense_accesses(mem_accesses, num_accesses, &num_condensed_accesses);
  free(mem_accesses);

  for (curr_access = 0; curr_access < num_condensed_accesses; curr_access++) {
    perform_op(condensed_mem_accesses[curr_access], curr_access);
  }
  print_stats();

  free(condensed_mem_accesses);
  cleanup();
}