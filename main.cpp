/**
 * main.cpp - B-Tree Database Implementation
 * 
 * A B-Tree database engine with persistent storage and LRU caching. Supports CRUD
 * operations, range queries, and full tree validation. Changes are saved on a normal
 * exit; there is no write-ahead log, so killing the process can lose or damage data.
 * 
 * KEY FEATURES:
 * - Persistent disk storage with 8-byte header (root + freelist pointer)
 * - LRU page cache (100 pages), trimmed between commands (see pager_trim)
 * - Persistent freelist using linked list in freed pages
 * - Graceful error handling with nullptr propagation
 * - B-Tree balancing: split, merge, and sibling borrowing
 * - Tree validation for structural integrity
 * 
 * TABLE OF CONTENTS:
 * 1. InputBuffer Functions    - REPL input handling
 * 2. Pager Functions          - Disk I/O, caching, freelist management
 * 3. Table Functions          - Database open/close operations
 * 4. Meta-Command Function    - .exit, .btree, .validate, etc.
 * 5. Parser Function          - SQL-like command parsing
 * 6. Serialization Functions  - Row encoding/decoding
 * 7. B-Tree Node Accessors    - Leaf and internal node field access
 * 8. B-Tree Operations        - Insert, delete, split, merge, borrow
 * 9. Executor Functions       - CRUD operation implementations
 * 10. Validation Functions    - Tree integrity checks
 * 11. Visualization Functions - Tree structure printing
 * 12. Main REPL               - Command loop
 */

#include "db.hpp"

using namespace std;

// --- InputBuffer Functions ---

/**
 * Creates and initializes a new input buffer for reading user commands.
 * Returns: Pointer to newly allocated InputBuffer
 */
InputBuffer* new_input_buffer() {
    return new InputBuffer();
}

/**
 * Reads a line of input from stdin into the buffer.
 * Parameters:
 *   input_buffer - Buffer to store the input line
 */
void read_input(InputBuffer* input_buffer) {
    getline(cin, input_buffer->buffer);
    if (cin.fail() && !cin.eof()) {
        cout << "Error reading input" << endl;
        exit(EXIT_FAILURE);
    }
}

/**
 * Frees memory allocated for an input buffer.
 * Parameters:
 *   input_buffer - Buffer to deallocate
 */
void close_input_buffer(InputBuffer* input_buffer) {
    delete input_buffer;
}

// --- Pager Functions ---

/**
 * Opens a database file and initializes the pager.
 * Creates a new file if it doesn't exist, or reads header from existing file.
 * Parameters:
 *   filename - Path to the database file
 * Returns: Pointer to initialized Pager with file opened and header loaded
 */
Pager* pager_open(const string& filename) {
    Pager* pager = new Pager();

    pager->file_stream.open(filename, ios::in | ios::out | ios::binary);

    if (!pager->file_stream.is_open()) {
        // File doesn't exist, create it
        pager->file_stream.open(filename, ios::in | ios::out | ios::binary | ios::trunc);
        if (!pager->file_stream.is_open()) {
             cout << "Failed to create database file: " << filename << endl;
             exit(EXIT_FAILURE);
        }
        // Initialize header for new file
        pager->root_page_num = 0; // Root starts at page 0
        pager->free_head = 0;     // No free pages initially
        pager->num_pages = 1;     // Start with one page (the root)
        pager->file_length = PAGE_SIZE + DB_FILE_HEADER_SIZE; // Header + 1 page

        // Write the initial header (root_page_num + free_head)
        pager->file_stream.seekp(0);
        pager->file_stream.write(reinterpret_cast<char*>(&pager->root_page_num), sizeof(pager->root_page_num));
        pager->file_stream.write(reinterpret_cast<char*>(&pager->free_head), sizeof(pager->free_head));
        // Ensure file is large enough for header + initial page
        char zero_page[PAGE_SIZE] = {0};
        pager->file_stream.seekp(DB_FILE_HEADER_SIZE);
        pager->file_stream.write(zero_page, PAGE_SIZE);
        pager->file_stream.flush(); // Make sure header is written
        
        // Note: The root page will be properly initialized in new_table()

    } else {
        // File exists, read header (root_page_num + free_head)
        pager->file_stream.seekg(0);
        pager->file_stream.read(reinterpret_cast<char*>(&pager->root_page_num), sizeof(pager->root_page_num));
        pager->file_stream.read(reinterpret_cast<char*>(&pager->free_head), sizeof(pager->free_head));
        if (pager->file_stream.fail()) {
            cout << "Error reading database file header: " << filename << endl;
            exit(EXIT_FAILURE);
        }

        // Calculate file length and page count based on actual size
        pager->file_stream.seekg(0, ios::end);
        pager->file_length = pager->file_stream.tellg();

        // Validate file length
        if (pager->file_length < DB_FILE_HEADER_SIZE || (pager->file_length - DB_FILE_HEADER_SIZE) % PAGE_SIZE != 0) {
            cout << "Error: Corrupt database file. Invalid size." << endl;
            exit(EXIT_FAILURE);
        }
        pager->num_pages = (pager->file_length - DB_FILE_HEADER_SIZE) / PAGE_SIZE;
    }


    // No need to initialize pages array; page_cache starts empty
    return pager;
}

/**
 * Calculates the byte offset for a given page number in the file.
 * Parameters:
 *   page_num - Page number to calculate offset for
 * Returns: Byte offset from start of file (accounting for 8-byte header)
 */
uint64_t get_page_file_offset(uint32_t page_num) {
    return DB_FILE_HEADER_SIZE + (uint64_t)page_num * PAGE_SIZE;
}

/**
 * Retrieves a page from the cache, loading it from disk if needed.
 * The returned pointer stays valid until the next pager_trim().
 * Parameters:
 *   pager    - Pager containing the file and cache
 *   page_num - Page number to retrieve (0-indexed)
 * Returns: Pointer to page data in memory, or nullptr on error
 */
void* pager_get_page(Pager* pager, uint32_t page_num) {
    if (page_num >= TABLE_MAX_PAGES) {
        cout << "Error: Tried to access page number out of bounds: " << page_num << endl;
        return nullptr;
    }

    // LRU Cache logic
    if (pager->page_cache.count(page_num)) {
        // Cache hit: move to front (MRU)
        pager->lru_list.erase(pager->lru_map[page_num]);
        pager->lru_list.push_front(page_num);
        pager->lru_map[page_num] = pager->lru_list.begin();
        return pager->page_cache[page_num];
    }

    // Cache miss. Nothing is evicted here: callers may still hold pointers to other
    // pages, and freeing one of those would be a use-after-free. See pager_trim().

    // Load page from disk
    void* new_page = new char[PAGE_SIZE];
    memset(new_page, 0, PAGE_SIZE);
    uint64_t file_offset = get_page_file_offset(page_num);
    uint32_t current_num_pages = (pager->file_length - DB_FILE_HEADER_SIZE) / PAGE_SIZE;
    if (page_num < current_num_pages) {
        pager->file_stream.seekg(file_offset);
        pager->file_stream.read(static_cast<char*>(new_page), PAGE_SIZE);
        if (pager->file_stream.fail()) {
            cout << "Error: Failed to read page " << page_num << " from file." << endl;
            pager->file_stream.clear(); // Let later reads and writes still work
            delete[] static_cast<char*>(new_page);
            return nullptr;
        }
        if (pager->file_stream.eof()) {
            pager->file_stream.clear();
        }
    }
    // Add to cache (MRU)
    pager->page_cache[page_num] = new_page;
    pager->lru_list.push_front(page_num);
    pager->lru_map[page_num] = pager->lru_list.begin();
    // Update num_pages if this is the highest page number seen so far
    if (page_num >= pager->num_pages) {
        pager->num_pages = page_num + 1;
    }
    return new_page;
}

/**
 * Evicts least recently used pages until the cache is back to PAGER_CACHE_SIZE.
 * Call only when no page pointers are held, such as between commands. A single
 * command may therefore go over the limit while it runs.
 * Parameters:
 *   pager - Pager whose cache to trim
 */
void pager_trim(Pager* pager) {
    while (pager->page_cache.size() > PAGER_CACHE_SIZE) {
        uint32_t lru_page_num = pager->lru_list.back();
        if (pager->dirty_pages.count(lru_page_num)) {
            if (pager_flush(pager, lru_page_num) != PAGER_SUCCESS) {
                pager->file_stream.clear();
                return; // Keep the page: dropping it would lose the change
            }
            pager->dirty_pages.erase(lru_page_num);
        }
        delete[] static_cast<char*>(pager->page_cache[lru_page_num]);
        pager->page_cache.erase(lru_page_num);
        pager->lru_map.erase(lru_page_num);
        pager->lru_list.pop_back();
    }
}

/**
 * Writes a page from cache to disk.
 * Parameters:
 *   pager    - Pager containing the file and cache
 *   page_num - Page number to flush to disk
 * Returns: PAGER_SUCCESS on success, PAGER_NULL_PAGE if page not in cache,
 *          PAGER_DISK_ERROR on write failure
 */
PagerResult pager_flush(Pager* pager, uint32_t page_num) {
    // Use page_cache instead of pages array
    if (pager->page_cache.count(page_num) == 0) {
        return PAGER_NULL_PAGE;
    }
    void* page_data = pager->page_cache[page_num];
    pager->file_stream.seekp(get_page_file_offset(page_num));
    pager->file_stream.write(static_cast<char*>(page_data), PAGE_SIZE);
    if (pager->file_stream.fail()) {
        return PAGER_DISK_ERROR;
    }
    // Ensure file_length is updated if we wrote a new page
    uint64_t expected_length = get_page_file_offset(page_num) + PAGE_SIZE;
    if (expected_length > pager->file_length) {
        pager->file_length = expected_length;
    }
    return PAGER_SUCCESS;
}

/**
 * Marks a page as dirty (modified) requiring flush to disk.
 * Parameters:
 *   pager    - Pager tracking dirty pages
 *   page_num - Page number that was modified
 */
void mark_page_dirty(Pager* pager, uint32_t page_num) {
    pager->dirty_pages.insert(page_num);
}

/**
 * Validates the freelist for cycles and invalid page numbers.
 * Used to detect corruption in the persistent freelist. Trims the cache as it goes,
 * so call it only when no page pointers are held.
 * Parameters:
 *   pager - Pager to validate
 * Returns: true if freelist is valid, false if cycle or invalid page detected
 */
bool validate_free_chain(Pager* pager) {
    if (pager->free_head == 0) {
        return true; // Empty freelist is valid
    }
    
    // Use a set to detect cycles - if we see a page twice, there's a cycle
    std::set<uint32_t> visited;
    uint32_t current = pager->free_head;
    
    while (current != 0) {
        // Check for invalid page number
        if (current >= TABLE_MAX_PAGES) {
            cout << "ERROR: Freelist contains invalid page number " << current << endl;
            return false;
        }
        
        // Check for cycle
        if (visited.find(current) != visited.end()) {
            cout << "ERROR: Freelist contains cycle at page " << current << endl;
            return false;
        }
        
        visited.insert(current);
        
        // Get next page in chain
        void* page = pager_get_page(pager, current);
        if (page == nullptr) {
            cout << "ERROR: Cannot load freelist page " << current << endl;
            return false;
        }
        
        uint32_t next_free;
        memcpy(&next_free, page, sizeof(uint32_t));
        current = next_free;
        pager_trim(pager); // Keep long chains within the cache limit
        
        // Safety: Limit chain length to prevent infinite loops
        if (visited.size() > pager->num_pages) {
            cout << "ERROR: Freelist chain too long (possible corruption)" << endl;
            return false;
        }
    }
    
    return true;
}

/**
 * Allocates a new page number, reusing from freelist if available.
 * Implements persistent freelist using linked list stored in freed pages.
 * Parameters:
 *   pager - Pager to allocate page from
 * Returns: Page number of newly allocated or reused page
 */
uint32_t get_unused_page_num(Pager* pager) {
    // The whole chain was validated in new_table(). Walking it again here would load
    // every free page on every allocation.

    // Persistent freelist: use free_head and linked list in file
    if (pager->free_head == 0) {
        // No free pages, allocate a new one
        return pager->num_pages++;
    }
    // Reuse page from freelist
    uint32_t page_num = pager->free_head;
    void* page = pager_get_page(pager, page_num);
    if (page == nullptr) {
        // Critical error: fallback to new page
        return pager->num_pages++;
    }
    // Read next free page from first 4 bytes
    memcpy(&pager->free_head, page, sizeof(uint32_t));
    // Clear page before reuse
    memset(page, 0, PAGE_SIZE);
    mark_page_dirty(pager, page_num);
    return page_num;
}

/**
 * Adds a page to the freelist for later reuse.
 * Stores next pointer in first 4 bytes of the freed page.
 * Parameters:
 *   pager    - Pager containing the freelist
 *   page_num - Page number to free and add to freelist
 */
void free_page(Pager* pager, uint32_t page_num) {
    // Persistent freelist: add page to front of linked list
    // Page 0 is always the first leaf, and 0 means "none" in the freelist
    if (pager == nullptr || page_num == 0 || page_num >= TABLE_MAX_PAGES) {
        return;
    }
    void* page = pager_get_page(pager, page_num);
    if (page == nullptr) {
        return;
    }
    // Write current free_head into first 4 bytes of freed page
    memset(page, 0, PAGE_SIZE);
    memcpy(page, &pager->free_head, sizeof(uint32_t));
    pager->free_head = page_num;
    mark_page_dirty(pager, page_num);
}

// --- Table/Pager Functions  ---

/**
 * Creates a new table by opening a database file.
 * Initializes root page if needed.
 * Parameters:
 *   filename - Path to database file
 * Returns: Pointer to initialized Table
 */
Table* new_table(const string& filename) {
    Table* table = new Table();
    Pager* pager = pager_open(filename); // Pager now reads root_page_num
    table->pager = pager;
    
    void* root_node = pager_get_page(pager, pager->root_page_num);
    if (root_node == nullptr) {
        cout << "Error: Cannot read the root page of " << filename << endl;
        exit(EXIT_FAILURE);
    }

    // A new file is one page of zeros: make that page an empty root leaf
    const char* bytes = static_cast<const char*>(root_node);
    bool is_blank = all_of(bytes, bytes + PAGE_SIZE, [](char byte) { return byte == 0; });
    if (pager->num_pages == 1 && is_blank) {
        initialize_leaf_node(root_node);
        set_node_root(root_node, true);
        mark_page_dirty(pager, pager->root_page_num);
    } else if (!is_node_root(root_node)) {
        // Stop without writing. Re-initializing the root here would erase the data.
        cout << "Error: " << filename << " is damaged: page " << pager->root_page_num
             << " is not a root page. The file was not changed." << endl;
        exit(EXIT_FAILURE);
    }

    if (!validate_free_chain(pager)) {
        cout << "Warning: Corrupt freelist detected. Free pages will not be reused." << endl;
        pager->free_head = 0;
    }

    return table;
}

/**
 * Closes the database, flushes all pages to disk, and frees memory.
 * Writes final header with root_page_num and free_head.
 * Parameters:
 *   table - Table to close and deallocate
 */
void free_table(Table* table) {
    Pager* pager = table->pager;

    // Flush only dirty pages (optimization: skip clean pages)
    bool had_flush_error = false;
    for (uint32_t page_num : pager->dirty_pages) {
        if (pager_flush(pager, page_num) != PAGER_SUCCESS) {
            cout << "Warning: Failed to flush dirty page " << page_num << ". Data may be lost." << endl;
            had_flush_error = true;
        }
    }
    
    // Free all cached pages
    for (auto const& [page_num, page_data] : pager->page_cache) {
        delete[] static_cast<char*>(page_data);
    }
    pager->page_cache.clear();
    pager->lru_list.clear();
    pager->lru_map.clear();
    pager->dirty_pages.clear();

    // --- WRITE FINAL HEADER ---
    if (pager->file_stream.is_open()) {
        pager->file_stream.seekp(0);
        pager->file_stream.write(reinterpret_cast<char*>(&pager->root_page_num), sizeof(uint32_t));
        pager->file_stream.write(reinterpret_cast<char*>(&pager->free_head), sizeof(uint32_t));
        pager->file_stream.flush();
        pager->file_stream.close();
    }

    if (had_flush_error) {
        cout << "Warning: Database close completed with errors." << endl;
    }

    delete pager;
    delete table;
}

// --- Meta-Command Function ---

/**
 * Executes meta-commands (commands starting with '.').
 * Supports: .exit, .btree, .validate, .constants, .debug
 * Parameters:
 *   input_buffer - Buffer containing the command
 *   table        - Table to operate on
 * Returns: META_COMMAND_SUCCESS or META_COMMAND_UNRECOGNIZED_COMMAND
 */
MetaCommandResult do_meta_command(InputBuffer* input_buffer, Table* table) {
    if (input_buffer->buffer == ".exit") {
        close_input_buffer(input_buffer);
        free_table(table);
        exit(EXIT_SUCCESS);
    } else if (input_buffer->buffer == ".btree") {
        cout << "Tree:" << endl;
        print_tree(table);
        return META_COMMAND_SUCCESS;
    } else if (input_buffer->buffer == ".validate") {
        validate_tree(table);
        return META_COMMAND_SUCCESS;
    } else if (input_buffer->buffer == ".constants") {
        cout << "Constants:" << endl;
        cout << "ROW_SIZE: " << ROW_SIZE << endl;
        cout << "COMMON_NODE_HEADER_SIZE: " << COMMON_NODE_HEADER_SIZE << endl;
        cout << "LEAF_NODE_HEADER_SIZE: " << LEAF_NODE_HEADER_SIZE << endl;
        cout << "LEAF_NODE_CELL_SIZE: " << LEAF_NODE_CELL_SIZE << endl;
        cout << "LEAF_NODE_SPACE_FOR_CELLS: " << LEAF_NODE_SPACE_FOR_CELLS << endl;
        cout << "LEAF_NODE_MAX_CELLS: " << LEAF_NODE_MAX_CELLS << endl;
        return META_COMMAND_SUCCESS;
    } else if (input_buffer->buffer == ".debug") {
        // ... (debug output remains the same, just uses pager->root_page_num) ...
         cout << "=== DEBUG INFO ===" << endl;
        cout << "Root page num: " << table->pager->root_page_num << endl; // Use pager's root
        cout << "Total pages: " << table->pager->num_pages << endl;

        // Check root page explicitly
        void* root_page = pager_get_page(table->pager, table->pager->root_page_num);
        cout << "\nRoot Page (" << table->pager->root_page_num << "):" << endl;
        cout << "  Node type: " << (get_node_type(root_page) == NODE_LEAF ? "LEAF" : "INTERNAL") << endl;
        cout << "  Is root: " << (is_node_root(root_page) ? "YES" : "NO") << endl;
         if (get_node_type(root_page) == NODE_LEAF) {
            cout << "  Num cells: " << *get_leaf_node_num_cells(root_page) << endl;
            cout << "  Next leaf: " << *get_leaf_node_next_leaf(root_page) << endl;
        } else {
            cout << "  Num keys: " << *get_internal_node_num_keys(root_page) << endl;
            cout << "  Left child: " << *get_internal_node_child(root_page, 0) << endl;
            cout << "  Right child: " << *get_internal_node_right_child(root_page) << endl;
            if (*get_internal_node_num_keys(root_page) > 0)
                 cout << "  Key[0]: " << *get_internal_node_key(root_page, 0) << endl;
        }


        // Check other relevant pages if needed (e.g., children of root)
        // ...

        return META_COMMAND_SUCCESS;
    }
    else {
        return META_COMMAND_UNRECOGNIZED_COMMAND;
    }
}

// --- Parser Function  ---

/**
 * Parses user input into a Statement structure.
 * Supports: insert, select, find, delete, update, range
 * Parameters:
 *   input_buffer - Buffer containing the command
 *   statement    - Output parameter to store parsed statement
 * Returns: PREPARE_SUCCESS, PREPARE_SYNTAX_ERROR, PREPARE_STRING_TOO_LONG,
 *          or PREPARE_UNRECOGNIZED_STATEMENT
 */
PrepareResult prepare_statement(InputBuffer* input_buffer, Statement* statement) {
    // INSERT
    if (input_buffer->buffer.rfind("insert", 0) == 0) {
        statement->type = STATEMENT_INSERT;
        stringstream ss(input_buffer->buffer);
        string command;
        int32_t temp_id;
        string username, email; // Reading into the char arrays would cut long values
        ss >> command >> temp_id >> username >> email;

        if (ss.fail()) {
            return PREPARE_SYNTAX_ERROR;
        }

        // Validate ID is non-negative
        if (temp_id < 0) {
            cout << "Error: ID must be a non-negative integer." << endl;
            return PREPARE_SYNTAX_ERROR;
        }
        
        statement->row_to_insert.id = static_cast<uint32_t>(temp_id);

        if (username.size() > COLUMN_USERNAME_SIZE || email.size() > COLUMN_EMAIL_SIZE) {
            return PREPARE_STRING_TOO_LONG;
        }
        strcpy(statement->row_to_insert.username, username.c_str());
        strcpy(statement->row_to_insert.email, email.c_str());
        return PREPARE_SUCCESS;
    }

    // SELECT
    if (input_buffer->buffer == "select") {
        statement->type = STATEMENT_SELECT;
        return PREPARE_SUCCESS;
    }

    // FIND
    if (input_buffer->buffer.rfind("find", 0) == 0) {
        statement->type = STATEMENT_FIND;
        stringstream ss(input_buffer->buffer);
        string command;
        int32_t temp_id;
        ss >> command >> temp_id;
        if (ss.fail()) {
            return PREPARE_SYNTAX_ERROR;
        }
        
        // Validate ID is non-negative
        if (temp_id < 0) {
            cout << "Error: ID must be a non-negative integer." << endl;
            return PREPARE_SYNTAX_ERROR;
        }
        
        statement->row_to_insert.id = static_cast<uint32_t>(temp_id);
        return PREPARE_SUCCESS;
    }

    // DELETE - NEW
    if (input_buffer->buffer.rfind("delete", 0) == 0) {
        statement->type = STATEMENT_DELETE;
        stringstream ss(input_buffer->buffer);
        string command;
        int32_t temp_id;
        ss >> command >> temp_id;
        if (ss.fail()) {
            return PREPARE_SYNTAX_ERROR;
        }
        
        // Validate ID is non-negative
        if (temp_id < 0) {
            cout << "Error: ID must be a non-negative integer." << endl;
            return PREPARE_SYNTAX_ERROR;
        }
        
        statement->row_to_insert.id = static_cast<uint32_t>(temp_id);
        return PREPARE_SUCCESS;
    }

    // UPDATE - NEW
    if (input_buffer->buffer.rfind("update", 0) == 0) {
        statement->type = STATEMENT_UPDATE;
        stringstream ss(input_buffer->buffer);
        string command;
        int32_t temp_id;
        string username, email; // Reading into the char arrays would cut long values
        ss >> command >> temp_id >> username >> email;

        if (ss.fail()) {
            return PREPARE_SYNTAX_ERROR;
        }

        // Validate ID is non-negative
        if (temp_id < 0) {
            cout << "Error: ID must be a non-negative integer." << endl;
            return PREPARE_SYNTAX_ERROR;
        }
        
        statement->row_to_insert.id = static_cast<uint32_t>(temp_id);

        if (username.size() > COLUMN_USERNAME_SIZE || email.size() > COLUMN_EMAIL_SIZE) {
            return PREPARE_STRING_TOO_LONG;
        }
        strcpy(statement->row_to_insert.username, username.c_str());
        strcpy(statement->row_to_insert.email, email.c_str());
        return PREPARE_SUCCESS;
    }

    // RANGE - NEW
    if (input_buffer->buffer.rfind("range", 0) == 0) {
        statement->type = STATEMENT_RANGE;
        stringstream ss(input_buffer->buffer);
        string command;
        int32_t temp_start, temp_end;
        ss >> command >> temp_start >> temp_end;
        if (ss.fail()) {
            return PREPARE_SYNTAX_ERROR;
        }
        
        // Validate both are non-negative
        if (temp_start < 0 || temp_end < 0) {
            cout << "Error: Range values must be non-negative integers." << endl;
            return PREPARE_SYNTAX_ERROR;
        }
        
        statement->range_start = static_cast<uint32_t>(temp_start);
        statement->range_end = static_cast<uint32_t>(temp_end);
        return PREPARE_SUCCESS;
    }

    return PREPARE_UNRECOGNIZED_STATEMENT;
}

// --- Storage/Serialization Functions  ---

/**
 * Serializes a Row structure into a byte buffer.
 * Parameters:
 *   source      - Row to serialize
 *   destination - Buffer to write serialized data (must be ROW_SIZE bytes)
 */
void serialize_row(Row* source, void* destination) {
    memcpy(static_cast<char*>(destination) + ID_OFFSET, &(source->id), ID_SIZE);
    strncpy(static_cast<char*>(destination) + USERNAME_OFFSET, source->username, USERNAME_SIZE);
    strncpy(static_cast<char*>(destination) + EMAIL_OFFSET, source->email, EMAIL_SIZE);
}

/**
 * Deserializes a byte buffer into a Row structure.
 * Parameters:
 *   source      - Buffer containing serialized row data
 *   destination - Row structure to populate
 */
void deserialize_row(void* source, Row* destination) {
    memcpy(&(destination->id), static_cast<char*>(source) + ID_OFFSET, ID_SIZE);
    strncpy(destination->username, static_cast<char*>(source) + USERNAME_OFFSET, USERNAME_SIZE);
    destination->username[USERNAME_SIZE] = '\0';
    strncpy(destination->email, static_cast<char*>(source) + EMAIL_OFFSET, EMAIL_SIZE);
    destination->email[EMAIL_SIZE] = '\0';
}

// --- B-TREE NODE ACCESSOR FUNCTIONS ---

// Leaf Node Accessors

/**
 * Returns pointer to the num_cells field of a leaf node.
 * Parameters:
 *   node - Pointer to leaf node page
 * Returns: Pointer to uint32_t num_cells field
 */
uint32_t* get_leaf_node_num_cells(void* node) {
    return reinterpret_cast<uint32_t*>(static_cast<char*>(node) + LEAF_NODE_NUM_CELLS_OFFSET);
}

/**
 * Returns pointer to a specific cell in a leaf node.
 * Parameters:
 *   node     - Pointer to leaf node page
 *   cell_num - Cell index (0-based)
 * Returns: Pointer to the cell (key + value pair)
 */
void* get_leaf_node_cell(void* node, uint32_t cell_num) {
    return static_cast<char*>(node) + LEAF_NODE_HEADER_SIZE + cell_num * LEAF_NODE_CELL_SIZE;
}

/**
 * Returns pointer to the key of a specific cell in a leaf node.
 * Parameters:
 *   node     - Pointer to leaf node page
 *   cell_num - Cell index (0-based)
 * Returns: Pointer to uint32_t key
 */
uint32_t* get_leaf_node_key(void* node, uint32_t cell_num) {
    return reinterpret_cast<uint32_t*>(get_leaf_node_cell(node, cell_num));
}

/**
 * Returns pointer to the value (Row) of a specific cell in a leaf node.
 * Parameters:
 *   node     - Pointer to leaf node page
 *   cell_num - Cell index (0-based)
 * Returns: Pointer to serialized Row data
 */
void* get_leaf_node_value(void* node, uint32_t cell_num) {
    return static_cast<char*>(get_leaf_node_cell(node, cell_num)) + LEAF_NODE_KEY_SIZE;
}

/**
 * Returns pointer to the next_leaf field of a leaf node.
 * Used for linked list of leaf nodes for range queries.
 * Parameters:
 *   node - Pointer to leaf node page
 * Returns: Pointer to uint32_t next_leaf page number
 */
uint32_t* get_leaf_node_next_leaf(void* node) {
    return reinterpret_cast<uint32_t*>(static_cast<char*>(node) + LEAF_NODE_NEXT_LEAF_OFFSET);
}

/**
 * Initializes a new leaf node with default values.
 * Parameters:
 *   node - Pointer to page to initialize as leaf node
 */
void initialize_leaf_node(void* node) {
    set_node_type(node, NODE_LEAF);
    set_node_root(node, false);
    *get_leaf_node_num_cells(node) = 0;
    *get_leaf_node_next_leaf(node) = 0;
}

// Internal Node Accessors

/**
 * Initializes a new internal node with default values.
 * Parameters:
 *   node - Pointer to page to initialize as internal node
 */
void initialize_internal_node(void* node) {
    set_node_type(node, NODE_INTERNAL);
    set_node_root(node, false);
    *get_internal_node_num_keys(node) = 0;
}

/**
 * Returns pointer to the num_keys field of an internal node.
 * Parameters:
 *   node - Pointer to internal node page
 * Returns: Pointer to uint32_t num_keys field
 */
uint32_t* get_internal_node_num_keys(void* node) {
    return reinterpret_cast<uint32_t*>(static_cast<char*>(node) + INTERNAL_NODE_NUM_KEYS_OFFSET);
}

/**
 * Returns pointer to the right_child field of an internal node.
 * The rightmost child pointer is stored separately from the cells.
 * Parameters:
 *   node - Pointer to internal node page
 * Returns: Pointer to uint32_t right_child page number
 */
uint32_t* get_internal_node_right_child(void* node) {
    return reinterpret_cast<uint32_t*>(static_cast<char*>(node) + INTERNAL_NODE_RIGHT_CHILD_OFFSET);
}

/**
 * Returns pointer to a specific child pointer in an internal node.
 * Returns nullptr if child_num is out of bounds (for error handling).
 * Parameters:
 *   node      - Pointer to internal node page
 *   child_num - Child index (0-based)
 * Returns: Pointer to uint32_t child page number, or nullptr if out of bounds
 */
uint32_t* get_internal_node_child(void* node, uint32_t child_num) {
    uint32_t num_keys = *get_internal_node_num_keys(node);
    if (child_num > num_keys) {
        // Return nullptr instead of exit(EXIT_FAILURE)
        return nullptr;
    }
    return reinterpret_cast<uint32_t*>(static_cast<char*>(node) + INTERNAL_NODE_HEADER_SIZE + child_num * INTERNAL_NODE_CELL_SIZE);
}

/**
 * Returns pointer to a specific key in an internal node.
 * Parameters:
 *   node    - Pointer to internal node page
 *   key_num - Key index (0-based)
 * Returns: Pointer to uint32_t key value
 */
uint32_t* get_internal_node_key(void* node, uint32_t key_num) {
    void* child_ptr = get_internal_node_child(node, key_num);
    return reinterpret_cast<uint32_t*>(reinterpret_cast<char*>(child_ptr) + INTERNAL_NODE_CHILD_SIZE);
}

/**
 * Returns the maximum key stored in a node (leaf or internal).
 * For leaf nodes, returns the last key. For internal nodes, recursively
 * finds the maximum key in the rightmost child.
 * Parameters:
 *   pager - Pager to access child pages
 *   node  - Node to find max key in
 * Returns: Maximum key value in the node
 */
uint32_t get_node_max_key(Pager* pager, void* node) {
    if (node == nullptr) {
        cout << "Error: get_node_max_key called with nullptr" << endl;
        return 0;
    }
    
    if (get_node_type(node) == NODE_LEAF) {
        // Handle empty leaf node case
        uint32_t num_cells = *get_leaf_node_num_cells(node);
        if (num_cells == 0) {
            cout << "Warning: Trying to get max key from empty leaf node" << endl;
            return 0;
        }
        return *get_leaf_node_key(node, num_cells - 1);
    } else {
        uint32_t right_child_page = *get_internal_node_right_child(node);
        if (right_child_page >= TABLE_MAX_PAGES) {
            cout << "Error: Invalid right child page number: " << right_child_page << endl;
            return 0;
        }
        void* right_child = pager_get_page(pager, right_child_page);
        if (right_child == nullptr) {
            cout << "Error: Could not get right child page" << endl;
            return 0;
        }
        return get_node_max_key(pager, right_child);
    }
}

// Common Node Accessors (work for both leaf and internal nodes)

/**
 * Gets the type of a node (NODE_LEAF or NODE_INTERNAL).
 * Parameters:
 *   node - Pointer to node page
 * Returns: NodeType enum value
 */
NodeType get_node_type(void* node) {
    uint8_t value = *reinterpret_cast<uint8_t*>(static_cast<char*>(node) + NODE_TYPE_OFFSET);
    return (NodeType)value;
}

/**
 * Sets the type of a node.
 * Parameters:
 *   node - Pointer to node page
 *   type - NodeType to set (NODE_LEAF or NODE_INTERNAL)
 */
void set_node_type(void* node, NodeType type) {
    uint8_t value = type;
    *reinterpret_cast<uint8_t*>(static_cast<char*>(node) + NODE_TYPE_OFFSET) = value;
}

/**
 * Checks if a node is the root node.
 * Parameters:
 *   node - Pointer to node page
 * Returns: true if node is root, false otherwise
 */
bool is_node_root(void* node) {
    uint8_t value = *reinterpret_cast<uint8_t*>(static_cast<char*>(node) + IS_ROOT_OFFSET);
    return (bool)value;
}

/**
 * Sets whether a node is the root node.
 * Parameters:
 *   node    - Pointer to node page
 *   is_root - true to mark as root, false otherwise
 */
void set_node_root(void* node, bool is_root) {
    uint8_t value = is_root;
    *reinterpret_cast<uint8_t*>(static_cast<char*>(node) + IS_ROOT_OFFSET) = value;
}

/**
 * Returns pointer to the parent page number field of a node.
 * Parameters:
 *   node - Pointer to node page
 * Returns: Pointer to uint32_t parent page number
 */
uint32_t* get_node_parent(void* node) {
    return reinterpret_cast<uint32_t*>(static_cast<char*>(node) + PARENT_POINTER_OFFSET);
}

// --- B-TREE CURSOR/INSERT FUNCTIONS ---

/**
 * Performs binary search to find a key in a leaf node.
 * Returns cursor positioned at the key if found, or at insertion point if not found.
 * Parameters:
 *   table    - Table to search in
 *   page_num - Page number of the leaf node
 *   key      - Key to search for
 * Returns: Cursor positioned at key or insertion point
 */
Cursor* leaf_node_find(Table* table, uint32_t page_num, uint32_t key) {
    void* node = pager_get_page(table->pager, page_num);
    if (node == nullptr) {
        return nullptr;
    }
    uint32_t num_cells = *get_leaf_node_num_cells(node);

    Cursor* cursor = new Cursor();
    cursor->table = table;
    cursor->page_num = page_num;

    uint32_t min_index = 0;
    uint32_t max_index = num_cells;
    while (min_index != max_index) {
        uint32_t index = (min_index + max_index) / 2;
        uint32_t key_at_index = *get_leaf_node_key(node, index);
        if (key == key_at_index) {
            cursor->cell_num = index;
            cursor->end_of_table = false;
            return cursor;
        }
        if (key < key_at_index) {
            max_index = index;
        } else {
            min_index = index + 1;
        }
    }

    cursor->cell_num = min_index;
    cursor->end_of_table = (cursor->cell_num == num_cells);
    return cursor;
}

/**
 * Finds the leaf node and position for a given key in the B-Tree.
 * Traverses from root through internal nodes to reach the appropriate leaf.
 * Parameters:
 *   table - Table to search in
 *   key   - Key to search for
 * Returns: Cursor positioned at key or insertion point in leaf node
 */
Cursor* table_find(Table* table, uint32_t key) {
    uint32_t page_num = table->pager->root_page_num; // Use pager's root
    void* node = pager_get_page(table->pager, page_num);
    if (node == nullptr) {
        return nullptr;
    }

    while (get_node_type(node) == NODE_INTERNAL) {
        uint32_t num_keys = *get_internal_node_num_keys(node);
        uint32_t min_index = 0;
        uint32_t max_index = num_keys;

        while (min_index != max_index) {
            uint32_t index = (min_index + max_index) / 2;
            uint32_t key_to_compare = *get_internal_node_key(node, index);
            if (key <= key_to_compare) {
                max_index = index;
            } else {
                min_index = index + 1;
            }
        }

        if (min_index == num_keys) {
            page_num = *get_internal_node_right_child(node);
        } else {
            uint32_t* child_ptr = get_internal_node_child(node, min_index);
            if (child_ptr == nullptr) {
                return nullptr;
            }
            page_num = *child_ptr;
        }

        node = pager_get_page(table->pager, page_num);
        if (node == nullptr) {
            return nullptr;
        }
    }

    return leaf_node_find(table, page_num, key);
}

/**
 * Returns a cursor pointing to the start of the table (smallest key).
 * Used for full table scans (SELECT).
 * Parameters:
 *   table - Table to get start cursor for
 * Returns: Cursor at first record, or end_of_table if empty
 */
Cursor* table_start(Table* table) {
    Cursor* cursor = table_find(table, 0); // Find starting from the correct root
    if (cursor == nullptr) {
        return nullptr;
    }
    void* node = pager_get_page(table->pager, cursor->page_num);
    if (node == nullptr) {
        delete cursor;
        return nullptr;
    }
    
    // CRITICAL FIX: Handle empty root after merge
    // If root is empty (all cells deleted), mark end_of_table
    uint32_t num_cells = *get_leaf_node_num_cells(node);
    cursor->end_of_table = (num_cells == 0);
    
    return cursor;
}

/**
 * Inserts a key-value pair into a leaf node at cursor position.
 * Assumes there is space in the node (caller must check and split if needed).
 * Parameters:
 *   cursor - Cursor pointing to insertion position
 *   key    - Key to insert
 *   value  - Row data to insert
 */
void leaf_node_insert(Cursor* cursor, uint32_t key, Row* value) {
    void* node = pager_get_page(cursor->table->pager, cursor->page_num);
    if (node == nullptr) {
        return;
    }
    uint32_t num_cells = *get_leaf_node_num_cells(node);

    if (cursor->cell_num < num_cells) {
        void* destination = get_leaf_node_cell(node, cursor->cell_num + 1);
        void* source = get_leaf_node_cell(node, cursor->cell_num);
        uint32_t bytes_to_move = (num_cells - cursor->cell_num) * LEAF_NODE_CELL_SIZE;
        memmove(destination, source, bytes_to_move);
    }

    *(get_leaf_node_num_cells(node)) += 1;
    *(get_leaf_node_key(node, cursor->cell_num)) = key;
    serialize_row(value, get_leaf_node_value(node, cursor->cell_num));
    
    // Mark page as dirty (modified)
    cursor->table->pager->dirty_pages.insert(cursor->page_num);
}

/**
 * An internal node's contents as plain lists. On the page, child pointers and keys
 * are interleaved (child 0, key 0, child 1, key 1, ...) with the last child in the
 * header, so moving entries directly on the page is easy to get wrong.
 * children.size() is always keys.size() + 1. Every key in children[i] is <= keys[i],
 * and every key in children[i + 1] is > keys[i].
 */
struct InternalEntries {
    vector<uint32_t> children;
    vector<uint32_t> keys;
};

/**
 * Reads an internal node's children and keys.
 * Parameters:
 *   node - Pointer to internal node page
 * Returns: The node's entries
 */
InternalEntries read_internal_entries(void* node) {
    InternalEntries entries;
    uint32_t num_keys = *get_internal_node_num_keys(node);
    for (uint32_t i = 0; i < num_keys; i++) {
        entries.children.push_back(*get_internal_node_child(node, i));
        entries.keys.push_back(*get_internal_node_key(node, i));
    }
    entries.children.push_back(*get_internal_node_right_child(node));
    return entries;
}

/**
 * Replaces an internal node's children and keys, and marks the page dirty.
 * Parameters:
 *   pager    - Pager holding the page
 *   page_num - Page number of the internal node
 *   entries  - New contents (at most INTERNAL_NODE_MAX_KEYS keys)
 */
void write_internal_entries(Pager* pager, uint32_t page_num, const InternalEntries& entries) {
    void* node = pager_get_page(pager, page_num);
    uint32_t num_keys = entries.keys.size();
    *get_internal_node_num_keys(node) = num_keys; // First: the accessors check bounds
    for (uint32_t i = 0; i < num_keys; i++) {
        *get_internal_node_child(node, i) = entries.children[i];
        *get_internal_node_key(node, i) = entries.keys[i];
    }
    *get_internal_node_right_child(node) = entries.children[num_keys];
    mark_page_dirty(pager, page_num);
}

/**
 * Sets a node's parent pointer and marks the node dirty.
 * Parameters:
 *   pager           - Pager holding the page
 *   page_num        - Page number of the child
 *   parent_page_num - Page number of its new parent
 */
void set_parent(Pager* pager, uint32_t page_num, uint32_t parent_page_num) {
    void* node = pager_get_page(pager, page_num);
    if (node == nullptr) {
        return;
    }
    *get_node_parent(node) = parent_page_num;
    mark_page_dirty(pager, page_num);
}

/**
 * Creates a new root node when the old root splits.
 * The old root becomes the left child, and a new sibling becomes the right child.
 * Parameters:
 *   table                 - Table to update
 *   separator             - Key between the two children (left <= separator < right)
 *   right_child_page_num  - Page number of the new right child (sibling)
 */
void create_new_root(Table* table, uint32_t separator, uint32_t right_child_page_num) {
    Pager* pager = table->pager;
    uint32_t left_child_page_num = pager->root_page_num; // Old root becomes left child
    uint32_t new_root_page_num = get_unused_page_num(pager);

    void* new_root = pager_get_page(pager, new_root_page_num);
    initialize_internal_node(new_root);
    set_node_root(new_root, true);
    write_internal_entries(pager, new_root_page_num,
                           {{left_child_page_num, right_child_page_num}, {separator}});

    set_node_root(pager_get_page(pager, left_child_page_num), false);
    set_parent(pager, left_child_page_num, new_root_page_num);
    set_parent(pager, right_child_page_num, new_root_page_num);

    // Update the pager's root page number
    pager->root_page_num = new_root_page_num;
}

/**
 * Links a new page into the tree after the page to its left was split.
 * Splits the parent too if it is full, which may continue up to the root.
 * Parameters:
 *   table          - Table containing the B-Tree
 *   left_page_num  - Page that was split (already in the tree)
 *   separator      - Key between the two pages (left <= separator < right)
 *   right_page_num - New page holding the upper half
 */
void insert_into_parent(Table* table, uint32_t left_page_num, uint32_t separator, uint32_t right_page_num) {
    Pager* pager = table->pager;
    void* left = pager_get_page(pager, left_page_num);
    if (is_node_root(left)) {
        create_new_root(table, separator, right_page_num);
        return;
    }

    uint32_t parent_page_num = *get_node_parent(left);
    void* parent = pager_get_page(pager, parent_page_num);
    int32_t index = find_child_index_in_parent(parent, left_page_num);
    if (index < 0) {
        cout << "Error: Could not find child in parent while splitting" << endl;
        return;
    }

    // The new page goes right after the old one and takes over its old key
    InternalEntries entries = read_internal_entries(parent);
    entries.children.insert(entries.children.begin() + index + 1, right_page_num);
    entries.keys.insert(entries.keys.begin() + index, separator);
    set_parent(pager, right_page_num, parent_page_num);

    if (entries.keys.size() <= INTERNAL_NODE_MAX_KEYS) {
        write_internal_entries(pager, parent_page_num, entries);
        return;
    }

    // Too many keys: the lower half stays, the middle key moves up, the rest move right
    uint32_t middle = entries.keys.size() / 2;
    uint32_t middle_key = entries.keys[middle];
    InternalEntries upper;
    upper.keys.assign(entries.keys.begin() + middle + 1, entries.keys.end());
    upper.children.assign(entries.children.begin() + middle + 1, entries.children.end());
    entries.keys.resize(middle);
    entries.children.resize(middle + 1);

    uint32_t new_page_num = get_unused_page_num(pager);
    initialize_internal_node(pager_get_page(pager, new_page_num));
    write_internal_entries(pager, parent_page_num, entries);
    write_internal_entries(pager, new_page_num, upper);
    for (uint32_t child_page_num : upper.children) {
        set_parent(pager, child_page_num, new_page_num);
    }

    insert_into_parent(table, parent_page_num, middle_key, new_page_num);
}

/**
 * Splits a full leaf node and inserts a new key-value pair.
 * The new row is placed before the parent is updated, so the key between the two
 * leaves always covers it.
 * Parameters:
 *   cursor - Cursor pointing to insertion position in full leaf
 *   key    - Key to insert
 *   value  - Row data to insert
 */
void leaf_node_split_and_insert(Cursor* cursor, uint32_t key, Row* value) {
    Pager* pager = cursor->table->pager;
    void* old_node = pager_get_page(pager, cursor->page_num);
    if (old_node == nullptr) {
        return;
    }

    uint32_t new_page_num = get_unused_page_num(pager);
    void* new_node = pager_get_page(pager, new_page_num);
    if (new_node == nullptr) {
        return;
    }
    initialize_leaf_node(new_node);
    *get_leaf_node_next_leaf(new_node) = *get_leaf_node_next_leaf(old_node);
    *get_leaf_node_next_leaf(old_node) = new_page_num;

    // Line up all cells, including the new one, in key order
    uint32_t num_cells = *get_leaf_node_num_cells(old_node);
    uint32_t position = cursor->cell_num;
    vector<char> cells((num_cells + 1) * LEAF_NODE_CELL_SIZE);
    char* new_cell = cells.data() + position * LEAF_NODE_CELL_SIZE;
    memcpy(cells.data(), get_leaf_node_cell(old_node, 0), position * LEAF_NODE_CELL_SIZE);
    memcpy(new_cell, &key, LEAF_NODE_KEY_SIZE);
    serialize_row(value, new_cell + LEAF_NODE_KEY_SIZE);
    memcpy(new_cell + LEAF_NODE_CELL_SIZE, get_leaf_node_cell(old_node, position),
           (num_cells - position) * LEAF_NODE_CELL_SIZE);

    // Lower half stays in the old leaf, upper half goes to the new one
    uint32_t left_count = (num_cells + 1) / 2;
    uint32_t right_count = num_cells + 1 - left_count;
    memcpy(get_leaf_node_cell(old_node, 0), cells.data(), left_count * LEAF_NODE_CELL_SIZE);
    memcpy(get_leaf_node_cell(new_node, 0), cells.data() + left_count * LEAF_NODE_CELL_SIZE,
           right_count * LEAF_NODE_CELL_SIZE);
    *get_leaf_node_num_cells(old_node) = left_count;
    *get_leaf_node_num_cells(new_node) = right_count;
    mark_page_dirty(pager, cursor->page_num);
    mark_page_dirty(pager, new_page_num);

    insert_into_parent(cursor->table, cursor->page_num, *get_leaf_node_key(old_node, left_count - 1), new_page_num);
}

/**
 * Deletes a cell from a leaf node at cursor position.
 * Shifts remaining cells left to fill the gap.
 * Parameters:
 *   cursor - Cursor pointing to cell to delete
 */
void leaf_node_delete(Cursor* cursor) {
    void* node = pager_get_page(cursor->table->pager, cursor->page_num);
    if (node == nullptr) {
        return;
    }
    uint32_t num_cells = *get_leaf_node_num_cells(node);

    for (uint32_t i = cursor->cell_num; i < num_cells - 1; i++) {
        void* dest = get_leaf_node_cell(node, i);
        void* src = get_leaf_node_cell(node, i + 1);
        memcpy(dest, src, LEAF_NODE_CELL_SIZE);
    }

    *get_leaf_node_num_cells(node) -= 1;
    mark_page_dirty(cursor->table->pager, cursor->page_num); // BUG FIX: Mark page dirty after delete
    
    // Check for underflow (only if not root)
    if (!is_node_root(node) && *get_leaf_node_num_cells(node) < LEAF_NODE_MIN_CELLS) {
        handle_leaf_underflow(cursor->table, cursor->page_num);
    }
}

/**
 * Finds the index of a child pointer in its parent node.
 * Used for rebalancing operations.
 * Parameters:
 *   parent         - Pointer to parent internal node
 *   child_page_num - Page number of child to find
 * Returns: Index of child in parent (0-based), or -1 if not found
 */
int32_t find_child_index_in_parent(void* parent, uint32_t child_page_num) {
    uint32_t num_keys = *get_internal_node_num_keys(parent);
    
    // Check right child first (common case for rightmost operations)
    if (*get_internal_node_right_child(parent) == child_page_num) {
        return num_keys; // Right child is at index num_keys
    }
    
    // OPTIMIZATION: Use binary search for O(log n) instead of O(n)
    // Note: Children may not be sorted by page number, so we use linear search
    // A true optimization would require maintaining a sorted index
    for (uint32_t i = 0; i < num_keys; i++) {
        if (*get_internal_node_child(parent, i) == child_page_num) {
            return i;
        }
    }
    
    return -1; // Not found
}

/**
 * Finishes a merge: updates the parent, which has just lost one child.
 * An empty root is replaced by its only child; other nodes may underflow in turn.
 * Parameters:
 *   table           - Table containing the B-Tree
 *   parent_page_num - Page number of the parent
 *   entries         - The parent's remaining children and keys
 */
void update_parent_after_merge(Table* table, uint32_t parent_page_num, const InternalEntries& entries) {
    Pager* pager = table->pager;
    void* parent = pager_get_page(pager, parent_page_num);

    if (is_node_root(parent) && entries.keys.empty()) {
        uint32_t new_root_page_num = entries.children[0];
        set_node_root(pager_get_page(pager, new_root_page_num), true);
        set_parent(pager, new_root_page_num, 0); // Root has no parent
        pager->root_page_num = new_root_page_num;
        free_page(pager, parent_page_num);
        return;
    }

    write_internal_entries(pager, parent_page_num, entries);
    if (!is_node_root(parent) && entries.keys.size() < INTERNAL_NODE_MIN_KEYS) {
        handle_internal_underflow(table, parent_page_num);
    }
}

/**
 * Handles underflow in a leaf node (< 50% full) after deletion.
 * Attempts to borrow from siblings, otherwise merges with a sibling.
 * May recursively trigger underflow handling in parent.
 * Parameters:
 *   table    - Table containing the B-Tree
 *   page_num - Page number of underflowing leaf node
 */
void handle_leaf_underflow(Table* table, uint32_t page_num) {
    Pager* pager = table->pager;
    void* node = pager_get_page(pager, page_num);
    if (node == nullptr || is_node_root(node)) {
        return; // The root may have fewer cells
    }

    uint32_t parent_page_num = *get_node_parent(node);
    void* parent = pager_get_page(pager, parent_page_num);
    int32_t index = parent == nullptr ? -1 : find_child_index_in_parent(parent, page_num);
    if (index < 0) {
        cout << "Error: Could not find child in parent during underflow handling" << endl;
        return;
    }

    InternalEntries entries = read_internal_entries(parent);
    bool has_left = index > 0;
    bool has_right = (uint32_t)index < entries.keys.size();
    uint32_t num_cells = *get_leaf_node_num_cells(node);

    // Try to borrow the first cell of the right sibling
    if (has_right) {
        uint32_t right_page_num = entries.children[index + 1];
        void* right = pager_get_page(pager, right_page_num);
        uint32_t right_cells = *get_leaf_node_num_cells(right);
        if (right_cells > LEAF_NODE_MIN_CELLS) {
            memcpy(get_leaf_node_cell(node, num_cells), get_leaf_node_cell(right, 0), LEAF_NODE_CELL_SIZE);
            memmove(get_leaf_node_cell(right, 0), get_leaf_node_cell(right, 1),
                    (right_cells - 1) * LEAF_NODE_CELL_SIZE);
            *get_leaf_node_num_cells(node) = num_cells + 1;
            *get_leaf_node_num_cells(right) = right_cells - 1;
            entries.keys[index] = *get_leaf_node_key(node, num_cells);
            write_internal_entries(pager, parent_page_num, entries);
            mark_page_dirty(pager, page_num);
            mark_page_dirty(pager, right_page_num);
            return;
        }
    }

    // Try to borrow the last cell of the left sibling
    if (has_left) {
        uint32_t left_page_num = entries.children[index - 1];
        void* left = pager_get_page(pager, left_page_num);
        uint32_t left_cells = *get_leaf_node_num_cells(left);
        if (left_cells > LEAF_NODE_MIN_CELLS) {
            memmove(get_leaf_node_cell(node, 1), get_leaf_node_cell(node, 0), num_cells * LEAF_NODE_CELL_SIZE);
            memcpy(get_leaf_node_cell(node, 0), get_leaf_node_cell(left, left_cells - 1), LEAF_NODE_CELL_SIZE);
            *get_leaf_node_num_cells(node) = num_cells + 1;
            *get_leaf_node_num_cells(left) = left_cells - 1;
            entries.keys[index - 1] = *get_leaf_node_key(left, left_cells - 2);
            write_internal_entries(pager, parent_page_num, entries);
            mark_page_dirty(pager, page_num);
            mark_page_dirty(pager, left_page_num);
            return;
        }
    }

    // Cannot borrow: merge two neighbours. Always empty the right one into the left,
    // because the leaf before them points to the left one (next_leaf).
    uint32_t left_index = has_left ? index - 1 : index;
    uint32_t left_page_num = entries.children[left_index];
    uint32_t right_page_num = entries.children[left_index + 1];
    void* left = pager_get_page(pager, left_page_num);
    void* right = pager_get_page(pager, right_page_num);
    uint32_t left_cells = *get_leaf_node_num_cells(left);
    uint32_t right_cells = *get_leaf_node_num_cells(right);

    memcpy(get_leaf_node_cell(left, left_cells), get_leaf_node_cell(right, 0), right_cells * LEAF_NODE_CELL_SIZE);
    *get_leaf_node_num_cells(left) = left_cells + right_cells;
    *get_leaf_node_next_leaf(left) = *get_leaf_node_next_leaf(right);
    mark_page_dirty(pager, left_page_num);
    free_page(pager, right_page_num);

    entries.keys.erase(entries.keys.begin() + left_index);
    entries.children.erase(entries.children.begin() + left_index + 1);
    update_parent_after_merge(table, parent_page_num, entries);
}

/**
 * Handles underflow in an internal node (< 50% full) after deletion.
 * Attempts to borrow from siblings, otherwise merges with a sibling.
 * May recursively trigger underflow handling in parent.
 * Parameters:
 *   table    - Table containing the B-Tree
 *   page_num - Page number of underflowing internal node
 */
void handle_internal_underflow(Table* table, uint32_t page_num) {
    Pager* pager = table->pager;
    void* node = pager_get_page(pager, page_num);
    if (node == nullptr || is_node_root(node)) {
        return;
    }

    uint32_t parent_page_num = *get_node_parent(node);
    void* parent = pager_get_page(pager, parent_page_num);
    int32_t index = parent == nullptr ? -1 : find_child_index_in_parent(parent, page_num);
    if (index < 0) {
        cout << "Error: Could not find child in parent during internal underflow handling" << endl;
        return;
    }

    InternalEntries parent_entries = read_internal_entries(parent);
    InternalEntries entries = read_internal_entries(node);
    bool has_left = index > 0;
    bool has_right = (uint32_t)index < parent_entries.keys.size();

    // Try to borrow the first child of the right sibling. Keys rotate through the
    // parent: its key comes down, and the sibling's first key goes up.
    if (has_right) {
        uint32_t right_page_num = parent_entries.children[index + 1];
        InternalEntries right = read_internal_entries(pager_get_page(pager, right_page_num));
        if (right.keys.size() > INTERNAL_NODE_MIN_KEYS) {
            uint32_t moved_child = right.children.front();
            entries.keys.push_back(parent_entries.keys[index]);
            entries.children.push_back(moved_child);
            parent_entries.keys[index] = right.keys.front();
            right.keys.erase(right.keys.begin());
            right.children.erase(right.children.begin());
            write_internal_entries(pager, page_num, entries);
            write_internal_entries(pager, right_page_num, right);
            write_internal_entries(pager, parent_page_num, parent_entries);
            set_parent(pager, moved_child, page_num);
            return;
        }
    }

    // Try to borrow the last child of the left sibling
    if (has_left) {
        uint32_t left_page_num = parent_entries.children[index - 1];
        InternalEntries left = read_internal_entries(pager_get_page(pager, left_page_num));
        if (left.keys.size() > INTERNAL_NODE_MIN_KEYS) {
            uint32_t moved_child = left.children.back();
            entries.keys.insert(entries.keys.begin(), parent_entries.keys[index - 1]);
            entries.children.insert(entries.children.begin(), moved_child);
            parent_entries.keys[index - 1] = left.keys.back();
            left.keys.pop_back();
            left.children.pop_back();
            write_internal_entries(pager, page_num, entries);
            write_internal_entries(pager, left_page_num, left);
            write_internal_entries(pager, parent_page_num, parent_entries);
            set_parent(pager, moved_child, page_num);
            return;
        }
    }

    // Cannot borrow: merge the right one of two neighbours into the left one.
    // The parent's key between them comes down to separate the two halves.
    uint32_t left_index = has_left ? index - 1 : index;
    uint32_t left_page_num = parent_entries.children[left_index];
    uint32_t right_page_num = parent_entries.children[left_index + 1];
    InternalEntries merged = read_internal_entries(pager_get_page(pager, left_page_num));
    InternalEntries right = read_internal_entries(pager_get_page(pager, right_page_num));

    merged.keys.push_back(parent_entries.keys[left_index]);
    merged.keys.insert(merged.keys.end(), right.keys.begin(), right.keys.end());
    merged.children.insert(merged.children.end(), right.children.begin(), right.children.end());
    write_internal_entries(pager, left_page_num, merged);
    for (uint32_t child_page_num : right.children) {
        set_parent(pager, child_page_num, left_page_num);
    }
    free_page(pager, right_page_num);

    parent_entries.keys.erase(parent_entries.keys.begin() + left_index);
    parent_entries.children.erase(parent_entries.children.begin() + left_index + 1);
    update_parent_after_merge(table, parent_page_num, parent_entries);
}

// --- Helper function to print a row  ---

/**
 * Prints a row in formatted output.
 * Parameters:
 *   row - Row to print
 */
void print_row(Row* row) {
    cout << "(" << row->id << ", "
         << row->username << ", "
         << row->email << ")" << endl;
}

// --- Helper struct for key lookup ---
struct KeyLocation {
    Cursor* cursor;
    void* node;
    bool key_found;
};

/**
 * Finds a key in the table and returns cursor and node information.
 * Parameters:
 *   table - Table to search in
 *   key   - Key to find
 * Returns: KeyLocation struct with cursor, node, and found flag
 */
KeyLocation find_key_location(Table* table, uint32_t key) {
    Cursor* cursor = table_find(table, key);
    if (cursor == nullptr) {
        return {nullptr, nullptr, false};
    }
    void* node = pager_get_page(table->pager, cursor->page_num);
    
    bool found = false;
    if (node != nullptr) {
        uint32_t num_cells = *get_leaf_node_num_cells(node);
        if (cursor->cell_num < num_cells) {
            uint32_t key_at_index = *get_leaf_node_key(node, cursor->cell_num);
            if (key_at_index == key) {
                found = true;
            }
        }
    }
    
    return {cursor, node, found};
}

// --- Executor Functions ---

/**
 * Executes an INSERT statement.
 * Checks for duplicate keys and splits nodes if necessary.
 * Parameters:
 *   statement - Statement containing row to insert
 *   table     - Table to insert into
 * Returns: EXECUTE_SUCCESS, EXECUTE_DUPLICATE_KEY, or error code
 */
ExecuteResult execute_insert(Statement* statement, Table* table) {
    // SAFETY: Comprehensive null guards
    if (statement == nullptr || table == nullptr) {
        cout << "Error: Null statement or table in execute_insert" << endl;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }
    
    Row* row_to_insert = &(statement->row_to_insert);
    uint32_t key = row_to_insert->id;

    KeyLocation loc = find_key_location(table, key);
    
    if (loc.cursor == nullptr || loc.node == nullptr) {
        if (loc.cursor) delete loc.cursor;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }
    
    if (loc.key_found) {
        delete loc.cursor;
        return EXECUTE_DUPLICATE_KEY;
    }

    uint32_t num_cells = *get_leaf_node_num_cells(loc.node);
    if (num_cells >= LEAF_NODE_MAX_CELLS) {
        // A split needs at most one new page per tree level plus a new root. Check first,
        // so that a full table is refused instead of half-changed.
        if (table->pager->num_pages + MAX_PAGES_PER_INSERT > TABLE_MAX_PAGES) {
            delete loc.cursor;
            return EXECUTE_TABLE_FULL;
        }
        leaf_node_split_and_insert(loc.cursor, key, row_to_insert);
        delete loc.cursor;
        return EXECUTE_SUCCESS;
    }

    leaf_node_insert(loc.cursor, key, row_to_insert);
    delete loc.cursor;
    return EXECUTE_SUCCESS;
}

/**
 * Executes a SELECT statement (full table scan).
 * Prints all rows in sorted order by traversing leaf nodes.
 * Parameters:
 *   statement - Statement (unused for SELECT)
 *   table     - Table to select from
 * Returns: EXECUTE_SUCCESS or error code
 */
ExecuteResult execute_select(Statement* statement, Table* table) {
    // SAFETY: Comprehensive null guards
    if (table == nullptr) {
        cout << "Error: Null table in execute_select" << endl;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }
    
    Cursor* cursor = table_start(table);
    if (cursor == nullptr) {
        cout << "Error: Could not create cursor in execute_select" << endl;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }
    Row row;
    uint32_t count = 0;

    while(!cursor->end_of_table) {
        pager_trim(table->pager); // Keep long scans within the cache limit
        void* leaf_node = pager_get_page(table->pager, cursor->page_num);
        if (leaf_node == nullptr) {
            delete cursor;
            return EXECUTE_PAGE_OUT_OF_BOUNDS;
        }
        uint32_t num_cells = *get_leaf_node_num_cells(leaf_node);

        while(cursor->cell_num < num_cells) {
            void* value = get_leaf_node_value(leaf_node, cursor->cell_num);
            deserialize_row(value, &row);
            print_row(&row);
            cursor->cell_num++;
            count++;
        }

        uint32_t next_leaf = *get_leaf_node_next_leaf(leaf_node);
        if (next_leaf == 0) {
            cursor->end_of_table = true;
        } else {
            cursor->page_num = next_leaf;
            cursor->cell_num = 0;
        }
    }

    cout << "Total rows: " << count << endl;
    delete cursor;
    return EXECUTE_SUCCESS;
}

/**
 * Executes a FIND statement (lookup by key).
 * Parameters:
 *   statement - Statement containing key to find
 *   table     - Table to search in
 * Returns: EXECUTE_SUCCESS, EXECUTE_RECORD_NOT_FOUND, or error code
 */
ExecuteResult execute_find(Statement* statement, Table* table) {
    // SAFETY: Comprehensive null guards
    if (statement == nullptr || table == nullptr) {
        cout << "Error: Null statement or table in execute_find" << endl;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }
    
    uint32_t key_to_find = statement->row_to_insert.id;
    KeyLocation loc = find_key_location(table, key_to_find);

    if (loc.cursor == nullptr || loc.node == nullptr) {
        if (loc.cursor) delete loc.cursor;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }

    if (loc.key_found) {
        Row row;
        deserialize_row(get_leaf_node_value(loc.node, loc.cursor->cell_num), &row);
        print_row(&row);
        delete loc.cursor;
        return EXECUTE_SUCCESS;
    }

    delete loc.cursor;
    return EXECUTE_RECORD_NOT_FOUND;
}

/**
 * Executes a DELETE statement.
 * Removes the record and handles underflow if necessary.
 * Parameters:
 *   statement - Statement containing key to delete
 *   table     - Table to delete from
 * Returns: EXECUTE_SUCCESS, EXECUTE_RECORD_NOT_FOUND, or error code
 */
ExecuteResult execute_delete(Statement* statement, Table* table) {
    // SAFETY: Comprehensive null guards
    if (statement == nullptr || table == nullptr) {
        cout << "Error: Null statement or table in execute_delete" << endl;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }
    
    uint32_t key_to_delete = statement->row_to_insert.id;
    KeyLocation loc = find_key_location(table, key_to_delete);

    if (loc.cursor == nullptr || loc.node == nullptr) {
        if (loc.cursor) delete loc.cursor;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }

    if (loc.key_found) {
        leaf_node_delete(loc.cursor);
        delete loc.cursor;
        return EXECUTE_SUCCESS;
    }

    delete loc.cursor;
    return EXECUTE_RECORD_NOT_FOUND;
}

/**
 * Executes an UPDATE statement.
 * Finds the record by key and updates username and email fields.
 * Parameters:
 *   statement - Statement containing key and new row data
 *   table     - Table to update
 * Returns: EXECUTE_SUCCESS, EXECUTE_RECORD_NOT_FOUND, or error code
 */
ExecuteResult execute_update(Statement* statement, Table* table) {
    // SAFETY: Comprehensive null guards
    if (statement == nullptr || table == nullptr) {
        cout << "Error: Null statement or table in execute_update" << endl;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }
    
    uint32_t key_to_update = statement->row_to_insert.id;
    KeyLocation loc = find_key_location(table, key_to_update);

    if (loc.cursor == nullptr || loc.node == nullptr) {
        if (loc.cursor) delete loc.cursor;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }

    if (loc.key_found) {
        Row* row_to_update = &(statement->row_to_insert);
        serialize_row(row_to_update, get_leaf_node_value(loc.node, loc.cursor->cell_num));
        mark_page_dirty(loc.cursor->table->pager, loc.cursor->page_num); // BUG FIX: Mark page dirty after update
        delete loc.cursor;
        return EXECUTE_SUCCESS;
    }

    delete loc.cursor;
    return EXECUTE_RECORD_NOT_FOUND;
}

/**
 * Executes a RANGE query (returns rows with keys in [start, end]).
 * Parameters:
 *   statement - Statement containing range_start and range_end
 *   table     - Table to query
 * Returns: EXECUTE_SUCCESS or error code
 */
ExecuteResult execute_range(Statement* statement, Table* table) {
    // SAFETY: Comprehensive null guards
    if (statement == nullptr || table == nullptr) {
        cout << "Error: Null statement or table in execute_range" << endl;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }
    
    uint32_t start_key = statement->range_start;
    uint32_t end_key = statement->range_end;

    if (start_key > end_key) {
        cout << "Error: Invalid range (start > end)" << endl;
        return EXECUTE_SUCCESS;
    }

    Cursor* cursor = table_find(table, start_key);
    if (cursor == nullptr) {
        cout << "Error: Could not create cursor in execute_range" << endl;
        return EXECUTE_PAGE_OUT_OF_BOUNDS;
    }
    // The start key may fall after the last row of its leaf: carry on to the next leaf
    cursor->end_of_table = false;
    Row row;
    uint32_t count = 0;

    while(!cursor->end_of_table) {
        pager_trim(table->pager); // Keep long scans within the cache limit
        void* leaf_node = pager_get_page(table->pager, cursor->page_num);
        if (leaf_node == nullptr) {
            delete cursor;
            return EXECUTE_PAGE_OUT_OF_BOUNDS;
        }
        uint32_t num_cells = *get_leaf_node_num_cells(leaf_node);

        while(cursor->cell_num < num_cells) {
            uint32_t current_key = *get_leaf_node_key(leaf_node, cursor->cell_num);

            if (current_key > end_key) {
                cout << "Total rows in range: " << count << endl;
                delete cursor;
                return EXECUTE_SUCCESS;
            }

            if (current_key >= start_key && current_key <= end_key) {
                void* value = get_leaf_node_value(leaf_node, cursor->cell_num);
                deserialize_row(value, &row);
                print_row(&row);
                count++;
            }

            cursor->cell_num++;
        }

        uint32_t next_leaf = *get_leaf_node_next_leaf(leaf_node);
        if (next_leaf == 0) {
            cursor->end_of_table = true;
        } else {
            cursor->page_num = next_leaf;
            cursor->cell_num = 0;
        }
    }

    cout << "Total rows in range: " << count << endl;
    delete cursor;
    return EXECUTE_SUCCESS;
}

/**
 * Dispatcher function that executes a statement based on its type.
 * Parameters:
 *   statement - Statement to execute
 *   table     - Table to operate on
 * Returns: ExecuteResult from the specific executor function
 */
ExecuteResult execute_statement(Statement* statement, Table* table) {
    switch (statement->type) {
        case (STATEMENT_INSERT):
            return execute_insert(statement, table);
        case (STATEMENT_SELECT):
            return execute_select(statement, table);
        case (STATEMENT_FIND):
            return execute_find(statement, table);
        case (STATEMENT_DELETE):
            return execute_delete(statement, table);
        case (STATEMENT_UPDATE):
            return execute_update(statement, table);
        case (STATEMENT_RANGE):
            return execute_range(statement, table);
    }
    return EXECUTE_SUCCESS;
}

/**
 * Recursively validates a B-Tree node and its subtree.
 * Checks key ordering, fill factor, uniform depth, and parent consistency.
 * Parameters:
 *   pager        - Pager to access pages
 *   page_num     - Page number of node to validate
 *   min_key      - Output: minimum key in subtree
 *   max_key      - Output: maximum key in subtree
 *   depth        - Output: depth of subtree
 *   is_root_call - true if this is the root node
 *   leaves       - Output: leaf page numbers, left to right
 * Returns: true if valid, false if validation fails
 */
bool validate_tree_node(Pager* pager, uint32_t page_num, uint32_t* min_key, uint32_t* max_key, int* depth, bool is_root_call, vector<uint32_t>& leaves) {
    if (pager == nullptr) {
        cout << "ERROR: Null pager in validate_tree_node" << endl;
        return false;
    }
    
    void* page = pager_get_page(pager, page_num);
    if (page == nullptr) {
        cout << "ERROR: Cannot load page " << page_num << endl;
        return false;
    }
    // Work on a copy, so the cache can be trimmed while checking a large tree
    vector<char> copy(static_cast<char*>(page), static_cast<char*>(page) + PAGE_SIZE);
    void* node = copy.data();
    pager_trim(pager);

    if (is_node_root(node) != is_root_call) {
        cout << "ERROR: Page " << page_num << " has a wrong root flag" << endl;
        return false;
    }
    
    if (get_node_type(node) == NODE_LEAF) {
        uint32_t num_cells = *get_leaf_node_num_cells(node);
        
        // Check cell count bounds
        if (num_cells > LEAF_NODE_MAX_CELLS) {
            cout << "ERROR: Leaf page " << page_num << " has too many cells: " << num_cells << endl;
            return false;
        }
        
        // Check minimum cells (except for root)
        if (!is_node_root(node) && num_cells < LEAF_NODE_MIN_CELLS) {
            cout << "ERROR: Non-root leaf page " << page_num << " has too few cells: " << num_cells << " (min: " << LEAF_NODE_MIN_CELLS << ")" << endl;
            return false;
        }
        
        // Check keys are sorted
        for (uint32_t i = 1; i < num_cells; i++) {
            uint32_t prev_key = *get_leaf_node_key(node, i - 1);
            uint32_t curr_key = *get_leaf_node_key(node, i);
            if (prev_key >= curr_key) {
                cout << "ERROR: Leaf page " << page_num << " has unsorted keys at index " << i - 1 << "-" << i << ": " << prev_key << " >= " << curr_key << endl;
                return false;
            }
        }
        
        // Set min/max for this leaf
        if (num_cells > 0) {
            if (min_key) *min_key = *get_leaf_node_key(node, 0);
            if (max_key) *max_key = *get_leaf_node_key(node, num_cells - 1);
        }
        
        leaves.push_back(page_num);
        *depth = 0;
        return true;
        
    } else { // Internal node
        uint32_t num_keys = *get_internal_node_num_keys(node);
        
        // Check key count bounds
        if (num_keys > INTERNAL_NODE_MAX_KEYS) {
            cout << "ERROR: Internal page " << page_num << " has too many keys: " << num_keys << endl;
            return false;
        }
        
        // Check minimum keys (except for root)
        if (!is_node_root(node) && num_keys < INTERNAL_NODE_MIN_KEYS) {
            cout << "ERROR: Non-root internal page " << page_num << " has too few keys: " << num_keys << " (min: " << INTERNAL_NODE_MIN_KEYS << ")" << endl;
            return false;
        }
        
        // Validate all children and check uniform depth
        int first_child_depth = -1;
        uint32_t prev_max = 0;
        uint32_t first_min = 0;
        
        for (uint32_t i = 0; i <= num_keys; i++) {
            uint32_t child_page_num = (i == num_keys) ? 
                *get_internal_node_right_child(node) : 
                *get_internal_node_child(node, i);
            
            void* child = pager_get_page(pager, child_page_num);
            if (child == nullptr || *get_node_parent(child) != page_num) {
                cout << "ERROR: Page " << child_page_num << " does not point back to its parent " << page_num << endl;
                return false;
            }

            uint32_t child_min, child_max;
            int child_depth;
            
            if (!validate_tree_node(pager, child_page_num, &child_min, &child_max, &child_depth, false, leaves)) {
                return false;
            }
            
            // Check uniform depth
            if (first_child_depth == -1) {
                first_child_depth = child_depth;
            } else if (child_depth != first_child_depth) {
                cout << "ERROR: Internal page " << page_num << " has children at different depths" << endl;
                return false;
            }
            
            // Check keys are sorted relative to children. A child at or below the previous
            // key would hold rows that a search never reaches.
            if (i > 0 && (child_min <= prev_max || child_min <= *get_internal_node_key(node, i - 1))) {
                cout << "ERROR: Internal page " << page_num << " has overlapping child ranges" << endl;
                return false;
            }
            
            prev_max = child_max;
            if (i == 0) {
                first_min = child_min;
            }
            
            // For non-rightmost children, verify the key separator
            if (i < num_keys) {
                uint32_t separator_key = *get_internal_node_key(node, i);
                if (separator_key < child_max) {
                    cout << "ERROR: Internal page " << page_num << " key[" << i << "]=" << separator_key << " is less than child max=" << child_max << endl;
                    return false;
                }
            }
        }
        
        if (min_key) *min_key = first_min;
        if (max_key) *max_key = prev_max;
        *depth = first_child_depth + 1;
        return true;
    }
}

/**
 * Validates the entire B-Tree for structural correctness.
 * Checks all invariants and prints validation results.
 * Parameters:
 *   table - Table containing the B-Tree to validate
 */
void validate_tree(Table* table) {
    if (table == nullptr || table->pager == nullptr) {
        cout << "ERROR: Null table or pager in validate_tree" << endl;
        return;
    }
    
    cout << "=== Validating B-Tree ===" << endl;
    
    // Validate freelist integrity first
    if (!validate_free_chain(table->pager)) {
        cout << "Freelist validation FAILED! (cycle or corruption detected)" << endl;
        return;
    }
    cout << "Freelist is valid" << endl;
    
    // Validate tree structure
    uint32_t min_key, max_key;
    int depth;
    vector<uint32_t> leaves;
    
    bool valid = validate_tree_node(table->pager, table->pager->root_page_num, &min_key, &max_key, &depth, true, leaves);

    // The leaf chain used by select and range must visit the same leaves in order
    for (size_t i = 0; valid && i < leaves.size(); i++) {
        uint32_t next = *get_leaf_node_next_leaf(pager_get_page(table->pager, leaves[i]));
        uint32_t expected = i + 1 < leaves.size() ? leaves[i + 1] : 0;
        if (next != expected) {
            cout << "ERROR: Leaf page " << leaves[i] << " links to " << next << " instead of " << expected << endl;
            valid = false;
        }
        pager_trim(table->pager);
    }
    
    if (valid) {
        cout << "Tree structure is valid! Depth: " << depth << endl;
    } else {
        cout << "Tree structure validation FAILED!" << endl;
    }
}

// --- Tree visualization functions ---

/**
 * Recursively prints a node and its children in tree format (internal implementation).
 * Parameters:
 *   pager        - Pager to access pages
 *   page_num     - Page number of node to print
 *   indent_level - Indentation level for formatting
 *   visited      - Set to track visited pages and detect cycles
 */
void print_node_internal(Pager* pager, uint32_t page_num, uint32_t indent_level, std::set<uint32_t>& visited) {
    // BUG FIX: Prevent infinite loops - check for cycles
    if (visited.count(page_num)) {
        for (uint32_t i = 0; i < indent_level; i++) {
            cout << "  ";
        }
        cout << "- ERROR: Cycle detected! Page " << page_num << " already visited" << endl;
        return;
    }
    
    // BUG FIX: Prevent infinite loops - limit recursion depth
    if (indent_level > 50) {
        for (uint32_t i = 0; i < indent_level; i++) {
            cout << "  ";
        }
        cout << "- ERROR: Max recursion depth exceeded (possible corruption)" << endl;
        return;
    }
    
    // BUG FIX: Validate page number before access
    if (page_num >= TABLE_MAX_PAGES) {
        for (uint32_t i = 0; i < indent_level; i++) {
            cout << "  ";
        }
        cout << "- ERROR: Invalid page number " << page_num << endl;
        return;
    }
    
    visited.insert(page_num);
    
    void* node = pager_get_page(pager, page_num);
    if (node == nullptr) {
        for (uint32_t i = 0; i < indent_level; i++) {
            cout << "  ";
        }
        cout << "- ERROR: Cannot access page " << page_num << endl;
        return;
    }
    uint32_t num_keys;

    for (uint32_t i = 0; i < indent_level; i++) {
        cout << "  ";
    }

    if (get_node_type(node) == NODE_LEAF) {
        num_keys = *get_leaf_node_num_cells(node);
        cout << "- leaf (page " << page_num << ", size " << num_keys << ", next " << *get_leaf_node_next_leaf(node) << ")" << endl;

        for (uint32_t i = 0; i < num_keys; i++) {
            for (uint32_t j = 0; j < indent_level + 1; j++) {
                cout << "  ";
            }
            cout << "- " << *get_leaf_node_key(node, i) << endl;
        }
    } else {
        num_keys = *get_internal_node_num_keys(node);
        cout << "- internal (page " << page_num << ", size " << num_keys << ")" << endl;

        for (uint32_t i = 0; i < num_keys; i++) {
            uint32_t child = *get_internal_node_child(node, i);
            print_node_internal(pager, child, indent_level + 1, visited);

            for (uint32_t j = 0; j < indent_level + 1; j++) {
                cout << "  ";
            }
            cout << "- key " << *get_internal_node_key(node, i) << endl;
        }

        uint32_t right_child = *get_internal_node_right_child(node);
        print_node_internal(pager, right_child, indent_level + 1, visited);
    }
}

/**
 * Recursively prints a node and its children in tree format.
 * Parameters:
 *   pager        - Pager to access pages
 *   page_num     - Page number of node to print
 *   indent_level - Indentation level for formatting
 */
void print_node(Pager* pager, uint32_t page_num, uint32_t indent_level) {
    std::set<uint32_t> visited;
    print_node_internal(pager, page_num, indent_level, visited);
}

/**
 * Prints the entire B-Tree structure starting from root.
 * Parameters:
 *   table - Table containing the B-Tree to print
 */
void print_tree(Table* table) {
    print_node(table->pager, table->pager->root_page_num, 0); // Use pager's root
}

// --- REPL (Main)  ---

/**
 * Prints the command prompt.
 */
void print_prompt() { 
    cout << "db > ";
    cout.flush(); // Ensure prompt is displayed immediately
}

/**
 * Main REPL (Read-Eval-Print Loop) for the database.
 * Opens database file, reads commands, executes them, and handles results.
 * Parameters:
 *   argc - Number of command-line arguments
 *   argv - Array of command-line arguments (argv[1] = database filename)
 * Returns: 0 on success, EXIT_FAILURE on error
 */
int main(int argc, char* argv[]) {
    if (argc < 2) {
        cout << "Must supply a database filename." << endl;
        exit(EXIT_FAILURE);
    }

    string filename = argv[1];
    Table* table = new_table(filename);
    InputBuffer* input_buffer = new_input_buffer();

    cout << "Enhanced SQLite Clone - Commands: .exit | .btree | .validate" << endl;

    while (true) {
        pager_trim(table->pager); // Safe point: no page pointers are held here
        print_prompt();
        read_input(input_buffer);
        if (cin.eof() && input_buffer->buffer.empty()) {
            input_buffer->buffer = ".exit"; // Input ended: save and stop
        }

        if (input_buffer->buffer.empty()) {
            continue;
        }

        if (input_buffer->buffer[0] == '.') {
            switch (do_meta_command(input_buffer, table)) {
                case (META_COMMAND_SUCCESS):
                    continue;
                case (META_COMMAND_UNRECOGNIZED_COMMAND):
                    cout << "Unrecognized command '" << input_buffer->buffer << "'" << endl;
                    continue;
            }
        }

        Statement statement;
        switch (prepare_statement(input_buffer, &statement)) {
            case (PREPARE_SUCCESS):
                break;
            case (PREPARE_SYNTAX_ERROR):
                cout << "Syntax error. Could not parse statement." << endl;
                continue;
            case (PREPARE_STRING_TOO_LONG):
                cout << "Error: String is too long." << endl;
                continue;
            case (PREPARE_UNRECOGNIZED_STATEMENT):
                cout << "Unrecognized keyword at start of '" << input_buffer->buffer << "'." << endl;
                continue;
        }

        switch (execute_statement(&statement, table)) {
            case (EXECUTE_SUCCESS):
                cout << "Executed." << endl;
                break;
            case (EXECUTE_TABLE_FULL):
                cout << "Error: Table full." << endl;
                break;
            case (EXECUTE_DUPLICATE_KEY):
                cout << "Error: Duplicate key." << endl;
                break;
            case (EXECUTE_RECORD_NOT_FOUND):
                cout << "Error: Record not found." << endl;
                break;
            case (EXECUTE_DISK_ERROR):
                cout << "Error: Disk I/O error. Check disk space and permissions." << endl;
                break;
            case (EXECUTE_PAGE_OUT_OF_BOUNDS):
                cout << "Error: Page out of bounds. Database may be too large." << endl;
                break;
        }
    }
}