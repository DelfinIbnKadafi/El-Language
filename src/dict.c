#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dict.h"

#define DICT_START_TABLE_SIZE 8

static unsigned int HashKey(const char* key) {
  unsigned int hash = 2166136261u;
  
  while(*key != '\0') {
    hash ^= (unsigned char) *key++;
    hash *= 16777619u;
  }
  
  return hash;
}

// Fill the hash index again from the entries (after the table grew, or an
// entry was removed)
static void RebuildTable(Dict* dict, int tableSize) {
  free(dict->table);
  
  dict->tableSize = tableSize;
  dict->table = calloc(tableSize, sizeof(int));
  
  if(dict->table == NULL) {
    printf("Out of memory\n");
    exit(1);
  }
  
  for(int i = 0; i < dict->count; i++) {
    unsigned int slot = HashKey(dict->entries[i].key) & (tableSize - 1);
    
    while(dict->table[slot] != 0) {
      slot = (slot + 1) & (tableSize - 1);
    }
    
    dict->table[slot] = i + 1;
  }
}

Dict* DictCreate(void) {
  Dict* dict = calloc(1, sizeof(Dict));
  
  if(dict == NULL) {
    printf("Out of memory\n");
    exit(1);
  }
  
  RebuildTable(dict, DICT_START_TABLE_SIZE);
  
  return dict;
}

static void FreeEntry(DictEntry* entry) {
  free(entry->key);
  free(entry->string);
  DictFree(entry->child);
}

void DictFree(Dict* dict) {
  if(dict == NULL) {
    return;
  }
  
  for(int i = 0; i < dict->count; i++) {
    FreeEntry(&dict->entries[i]);
  }
  
  free(dict->entries);
  free(dict->table);
  free(dict);
}

DictEntry* DictFind(Dict* dict, const char* key) {
  unsigned int slot = HashKey(key) & (dict->tableSize - 1);
  
  while(dict->table[slot] != 0) {
    DictEntry* entry = &dict->entries[dict->table[slot] - 1];
    
    if(strcmp(entry->key, key) == 0) {
      return entry;
    }
    
    slot = (slot + 1) & (dict->tableSize - 1);
  }
  
  return NULL;
}

// Entry for 'key', adding an empty one at the end if it is not there yet
static DictEntry* FindOrAdd(Dict* dict, const char* key) {
  DictEntry* found = DictFind(dict, key);
  
  if(found != NULL) {
    free(found->string);
    found->string = NULL;
    
    DictFree(found->child);
    found->child = NULL;
    
    return found;
  }
  
  if(dict->count >= dict->capacity) {
    int capacity = dict->capacity == 0 ? 8 : dict->capacity * 2;
    DictEntry* entries = realloc(dict->entries, capacity * sizeof(DictEntry));
    
    if(entries == NULL) {
      printf("Out of memory\n");
      exit(1);
    }
    
    dict->entries = entries;
    dict->capacity = capacity;
  }
  
  DictEntry* entry = &dict->entries[dict->count];
  
  memset(entry, 0, sizeof(DictEntry));
  entry->key = DupString(key);
  
  dict->count++;
  
  if(dict->count * 2 >= dict->tableSize) {
    RebuildTable(dict, dict->tableSize * 2);
  } else {
    unsigned int slot = HashKey(key) & (dict->tableSize - 1);
    
    while(dict->table[slot] != 0) {
      slot = (slot + 1) & (dict->tableSize - 1);
    }
    
    dict->table[slot] = dict->count;
  }
  
  return entry;
}

void DictSetNumber(Dict* dict, const char* key, VarType type, double value) {
  DictEntry* entry = FindOrAdd(dict, key);
  
  entry->type = type;
  entry->number = value;
}

void DictSetString(Dict* dict, const char* key, const char* value) {
  // 'value' may point into the entry being replaced, so copy it first
  char* copy = DupString(value);
  DictEntry* entry = FindOrAdd(dict, key);
  
  entry->type = VAR_STR;
  entry->number = 0;
  entry->string = copy;
}

void DictSetNone(Dict* dict, const char* key) {
  DictEntry* entry = FindOrAdd(dict, key);
  
  entry->type = VAR_NONE;
  entry->number = 0;
}

int DictSetChild(Dict* dict, const char* key, Dict* child) {
  if(child->depth + 1 > MAX_DICT_DEPTH) {
    return 0;
  }
  
  DictEntry* entry = FindOrAdd(dict, key);
  
  entry->type = VAR_DICT;
  entry->number = 0;
  entry->child = child;
  
  if(child->depth + 1 > dict->depth) {
    dict->depth = child->depth + 1;
  }
  
  return 1;
}

Dict* DictClone(Dict* dict) {
  Dict* copy = DictCreate();
  
  for(int i = 0; i < dict->count; i++) {
    DictEntry* entry = &dict->entries[i];
    
    if(entry->type == VAR_STR) {
      DictSetString(copy, entry->key, entry->string);
    } else if(entry->type == VAR_NONE) {
      DictSetNone(copy, entry->key);
    } else if(entry->type == VAR_DICT) {
      Dict* cloned = DictClone(entry->child);
      
      if(!DictSetChild(copy, entry->key, cloned)) {
        DictFree(cloned);
      }
    } else {
      DictSetNumber(copy, entry->key, entry->type, entry->number);
    }
  }
  
  return copy;
}

void DictClear(Dict* dict) {
  for(int i = 0; i < dict->count; i++) {
    FreeEntry(&dict->entries[i]);
  }
  
  dict->count = 0;
  dict->depth = 0;
  
  RebuildTable(dict, DICT_START_TABLE_SIZE);
}

void DictCopyInto(Dict* dest, Dict* source) {
  if(dest == source) {
    return;
  }
  
  // The copy is made before anything is cleared: 'source' can be inside
  // 'dest' (dest = dest["inner"]), and clearing would free it
  Dict* copy = DictClone(source);
  
  DictClear(dest);
  
  for(int i = 0; i < copy->count; i++) {
    DictEntry* entry = &copy->entries[i];
    
    if(entry->type == VAR_STR) {
      DictSetString(dest, entry->key, entry->string);
    } else if(entry->type == VAR_NONE) {
      DictSetNone(dest, entry->key);
    } else if(entry->type == VAR_DICT) {
      // Move the nested dictionary over instead of copying it again
      if(!DictSetChild(dest, entry->key, entry->child)) {
        DictFree(entry->child);
      }
      
      entry->child = NULL;
    } else {
      DictSetNumber(dest, entry->key, entry->type, entry->number);
    }
  }
  
  DictFree(copy);
}

int DictRemove(Dict* dict, const char* key) {
  DictEntry* entry = DictFind(dict, key);
  
  if(entry == NULL) {
    return 0;
  }
  
  int index = (int) (entry - dict->entries);
  unsigned int mask = (unsigned int) dict->tableSize - 1;
  
  // Close the hole in the linear-probing chain before shifting the entries,
  // so lookups stay valid without rehashing every key.
  unsigned int slot = HashKey(entry->key) & mask;
  
  while(dict->table[slot] != index + 1) {
    slot = (slot + 1) & mask;
  }
  
  unsigned int hole = slot;
  
  dict->table[hole] = 0;
  
  for(unsigned int probe = (hole + 1) & mask; dict->table[probe] != 0; probe = (probe + 1) & mask) {
    int entryIndex = dict->table[probe] - 1;
    unsigned int ideal = HashKey(dict->entries[entryIndex].key) & mask;
    int canMove = probe > hole ?
      (ideal <= hole || ideal > probe) :
      (ideal <= hole && ideal > probe);
    
    if(canMove) {
      dict->table[hole] = dict->table[probe];
      dict->table[probe] = 0;
      hole = probe;
    }
  }
  
  FreeEntry(entry);
  
  for(int i = index; i < dict->count - 1; i++) {
    dict->entries[i] = dict->entries[i + 1];
  }
  
  dict->count--;
  
  // Entry indices after 'index' moved down by one; update the hash index to
  // match while keeping the order of the remaining keys.
  for(int i = 0; i < dict->tableSize; i++) {
    if(dict->table[i] > index + 1) {
      dict->table[i]--;
    }
  }
  
  return 1;
}

const char* DictTypeName(VarType type) {
  if(type == VAR_INT) {
    return "int";
  }
  
  if(type == VAR_FLOAT) {
    return "float";
  }
  
  if(type == VAR_BOOL) {
    return "bool";
  }
  
  if(type == VAR_NONE) {
    return "NONE";
  }
  
  if(type == VAR_DICT) {
    return "dict";
  }
  
  return "str";
}

const char* DictTypeNameWithArticle(VarType type) {
  if(type == VAR_INT) {
    return "an int";
  }
  
  if(type == VAR_FLOAT) {
    return "a float";
  }
  
  if(type == VAR_BOOL) {
    return "a bool";
  }
  
  if(type == VAR_NONE) {
    return "NONE";
  }
  
  if(type == VAR_DICT) {
    return "a dict";
  }
  
  return "a str";
}
