# ArborDB - A B-Tree Database Engine in C++

> *"Arbor" (Latin for tree) - A database rooted in elegant tree structures*

[![Language](https://img.shields.io/badge/Language-C%2B%2B20-blue.svg)](https://isocpp.org/)

A small database engine written from scratch in C++20. It stores rows in a B-Tree on disk, keeps recently used pages in an LRU cache, and reuses deleted pages. It is a learning project, not a production database: see [Known Limitations](#-known-limitations).

---

## 🎯 Key Features

- **B-Tree storage** with node splitting, merging and borrowing. Rows are kept in the leaves, which are linked for fast range scans (a B+ tree layout)
- **Persistent storage** in a single binary file, saved on `.exit` or when input ends
- **LRU page cache** of 100 pages that writes back only the pages that changed
- **Persistent freelist** that reuses deleted pages, so the file does not grow needlessly
- **Insert, select, find, update, delete and range queries**
- **`.validate` command** that checks the whole tree, the leaf chain and the freelist

---

## 🚀 Quick Start

### Build
```bash
cmake -S . -B cmake-build-debug
cmake --build cmake-build-debug
```

### Run
```bash
./cmake-build-debug/ArborDB.exe mydb.db
```

### Example Session
```sql
db > insert 1 alice alice@example.com
Executed.
db > insert 2 bob bob@example.com
Executed.
db > select
(1, alice, alice@example.com)
(2, bob, bob@example.com)
Total rows: 2
Executed.
db > .btree
Tree:
- leaf (page 0, size 2, next 0)
  - 1
  - 2
db > .validate
=== Validating B-Tree ===
Freelist is valid
Tree structure is valid! Depth: 0
db > .exit
```

---

## 📋 Supported Commands

### Data Operations
- `insert <id> <username> <email>` - Insert a record
- `select` - Display all records in sorted order
- `find <id>` - Find specific record
- `delete <id>` - Delete a record
- `update <id> <username> <email>` - Update a record
- `range <start> <end>` - Query range of IDs

### Meta Commands
- `.btree` - Visualize B-Tree structure
- `.validate` - Check tree integrity and freelist health
- `.constants` - Display B-Tree configuration
- `.debug` - Show internal state
- `.exit` - Save changes and exit

---

## 📊 Performance

Measured with 100,000 rows in random order, release build (`-O2`), on a 12-thread Windows PC. Times include parsing the command and printing the result.

| Operation | Complexity | Average time |
|-----------|------------|--------------|
| Insert | O(log n) | 33 µs |
| Find | O(log n) | 18 µs |
| Update | O(log n) | 28 µs |
| Delete | O(log n) | 40 µs |
| Range (100 rows) | O(log n + k) | 0.3 ms |

The file was 44 MB and the tree was 3 levels deep. Changes are not forced to disk after each command, so these times do not include waiting for the disk.

---

## 🧪 Testing

```bash
python test.py                        # 31 core tests
python test_bug_fixes.py              # 4 tests for earlier bugs
python test_rebalance_persistence.py  # 5 tests that rebalancing survives a restart
python test_random_ops.py             # 58 randomized checks
```

`test_random_ops.py` runs thousands of random commands, restarts the database between phases, and compares every row with a plain Python dict. It also inserts and then deletes 10,000 rows in ascending, descending and random order. It runs on two builds: the normal one, and `ArborDB_tiny`, which has 4 keys per internal node and a 4-page cache, so a few hundred rows make a deep tree.

---

## 🏗️ Architecture

### System Components
```
┌─────────────────────────────────────────────────┐
│                  REPL (main.cpp)                │
│          Command Parser & Executor              │
└──────────────┬──────────────────────────────────┘
               │
┌──────────────▼──────────────────────────────────┐
│              B-Tree Engine                      │
│  • Cursor Navigation                            │
│  • Insert/Delete/Update Logic                   │
│  • Split/Merge/Borrow Operations                │
└──────────────┬──────────────────────────────────┘
               │
┌──────────────▼──────────────────────────────────┐
│              Pager (Cache Layer)                │
│  • LRU Cache (100 pages)                        │
│  • Eviction between commands                    │
│  • Dirty Page Tracking (std::set)               │
│  • Selective Flush (only modified pages)        │
└──────────────┬──────────────────────────────────┘
               │
┌──────────────▼──────────────────────────────────┐
│           Disk Storage (Binary)                 │
│  • Header (8 bytes): root + freelist            │
│  • Pages (4096 bytes each)                      │
│  • Freelist (linked in pages)                   │
│  • Freelist checked for cycles when opened      │
└─────────────────────────────────────────────────┘
```

### B-Tree Parameters
```cpp
PAGE_SIZE = 4096 bytes
LEAF_NODE_MAX_CELLS = 13
INTERNAL_NODE_MAX_KEYS = 510
LEAF_NODE_MIN_CELLS = 6
INTERNAL_NODE_MIN_KEYS = 255
```

### File Format
```
[Header: 8 bytes]
  - root_page_num (4 bytes)
  - free_head (4 bytes)

[Pages: 4096 bytes each]
  - Page 0, Page 1, ..., Page N
```

---

## 💡 Key Algorithms

### 1. Binary Search Descent
Navigates internal nodes using binary search: **O(log n)**

### 2. Page Cache
Pages are loaded on demand and tracked in LRU order. Eviction happens only between commands and during scans, when no code holds a pointer to a page. A single command can therefore go over 100 pages for a moment. Only changed pages are written back.

### 3. Splitting
A full leaf is split with the new row already in place, then the key between the two halves goes to the parent. If the parent is full it splits too, up to the root.

### 4. Borrowing and Merging
When a node falls below its minimum, it takes one entry from a neighbour that can spare it. If neither can, two neighbours merge and the parent loses a key, which can repeat up to the root. The right node is always emptied into the left one, so the leaf chain stays intact.

### 5. Freelist
Freed pages form a linked list inside the file and are reused before the file grows. The list is checked for cycles when the database is opened.

---

## 🐞 Bugs Worth Knowing About

- **Data loss and crashes (fixed December 2026).** Mixed inserts and deletes could lose rows, and the program crashed after about 3,600 inserts. The causes were pages evicted while still in use, a broken leaf chain after merges, parent entries shifted incorrectly, and rows filed under the wrong parent key. `.validate` could also call a damaged tree valid. The 40 tests at the time caught none of this, which is why `test_random_ops.py` exists. Files damaged by older versions cannot be repaired.
- **Changes lost on restart (fixed November 2025).** Updates, deletes and rebalancing did not mark their pages as changed, so they were never written to disk.

---

## 🎓 Educational Value

### Data Structures Demonstrated
- B-Tree (self-balancing tree with high branching factor)
- Paging system (disk I/O management)
- Cursor pattern (iterator over tree)
- Freelist (memory allocation with recycling)
- LRU Cache (eviction policy using map + list)

### Algorithms Demonstrated
- Binary search (in-node key search)
- Recursion (tree traversal, underflow handling)
- Merge/split operations (balancing)
- Serialization (binary I/O)
- Cycle detection (visited set)

### Systems Programming Concepts
- File I/O (fstream, seekg/seekp, binary format)
- Memory management (new/delete, memcpy/memmove)
- Caching (LRU eviction policy)
- Persistence (page writes, file header)

---

## 📈 Complexity Analysis

| Operation | Time |
|-----------|------|
| Insert, Find, Update, Delete | O(log n) |
| Range (k rows) | O(log n + k) |
| Select | O(n) |

- **Disk:** O(n). Leaves other than the root hold 6 to 13 rows
- **Memory:** about 400 KB for the page cache between commands

---

## 🔬 Validation & Correctness

The `.validate` command checks that:
1. The freelist has no cycles or invalid page numbers
2. Keys are sorted within each leaf and across the tree
3. Every node other than the root holds at least its minimum number of entries
4. All leaves are at the same depth
5. Parent pointers match the actual structure
6. The keys in internal nodes correctly separate their children
7. The leaf chain visits every leaf, in order

It does not check the row contents, and there are no checksums.

---

## 🐛 Known Limitations

1. **Not Crash-Safe** - Changes are only complete after a normal exit. Killing the program or losing power can lose or damage data, because there is no write-ahead log
2. **Single-Threaded** - No concurrent access support
3. **No Transactions** - No ACID guarantees or rollback
4. **Fixed Schema** - One table with id, username (32 characters) and email (255 characters)
5. **Simple Parser** - Doesn't handle quoted strings with spaces
6. **Size Limit** - About 400 MB per database (100,000 pages)

---

## 🚀 Future Enhancements

### Short-term
- [ ] Secondary indexes (for non-primary key queries)
- [ ] Query optimizer (cost-based query planning)
- [ ] Compression (such as LZ4)

### Long-term
- [ ] Concurrency control (reader-writer locks or MVCC)
- [ ] Write-Ahead Log (WAL) for crash safety
- [ ] Network protocol (client-server with SQL support)
- [ ] Full SQL parser and execution engine
- [ ] Allowing custome table to be built as needed
- [ ] Allowing multiple tables with relations to each others
- [ ] Allowing multiple people to work on same table / database at same time.

---

## 📝 License

MIT License - Free for educational and personal use.

---

## 👤 Author

**Abhijit Kumar**  
Software Engineer | Database Internals Enthusiast  
GitHub: [@Abhijit-Kumar-GitHub](https://github.com/Abhijit-Kumar-GitHub)

*Built as part of competitive programming course project, November 2025*

---

## 🌟 Acknowledgments

- Inspired by [SQLite](https://www.sqlite.org/) architecture
- B-Tree implementation based on Knuth's *The Art of Computer Programming*
- Testing methodology influenced by database research papers
- Special thanks to [Spanning Tree](https://www.youtube.com/@SpanningTree) youtube channel for amazing visualization and simplifying the complex concept of B-Trees into something so elegant and seemingly trivial. This [video](https://youtu.be/K1a2Bk8NrYQ?si=_M1b_Y9ngHmEGIy3
) was the inspiration and the reason for this project.

---

**⭐ If this helped you understand database internals or B-Trees, give it a star!**

---

*Last Updated: December 28, 2026*
