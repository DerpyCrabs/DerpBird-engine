// SPDX-License-Identifier: BSD-2-Clause

//! One-time import of the two DerpBird snapshot formats. Both use UTF-16LE names and
//! structured-clone values. Version 2 kept each store in a separate SQLite row.

use std::collections::{BTreeMap, HashSet};
use std::rc::Rc;

use libipc_rust::wire::Utf16String;

use super::persistence::{Persistence, Write};
use super::row_format::{
    FORMAT, PersistedDatabase, PersistedIndex, PersistedIndexKeys, PersistedObjectStore, Row, encode,
};
use super::store::KeyPath;
use crate::indexed_db::Name;
use crate::indexed_db::key::Key;
use crate::indexed_db::key_range::OrderedKey;

fn utf16(bytes: &[u8]) -> Option<Name> {
    if !bytes.len().is_multiple_of(2) {
        return None;
    }
    Some(Utf16String(
        bytes
            .chunks_exact(2)
            .map(|p| u16::from_le_bytes([p[0], p[1]]))
            .collect(),
    ))
}

fn count(input: &mut &[u8]) -> Option<usize> {
    let count = u32::read(input)? as usize;
    (count <= input.len()).then_some(count)
}

fn bytes<'a>(input: &mut &'a [u8], width: usize) -> Option<&'a [u8]> {
    let n = count(input)?.checked_mul(width)?;
    let (value, rest) = input.split_at_checked(n)?;
    *input = rest;
    Some(value)
}

fn name(input: &mut &[u8]) -> Option<Name> {
    utf16(bytes(input, 2)?)
}

fn path(input: &mut &[u8]) -> Option<Option<KeyPath>> {
    Some(match u8::read(input)? {
        0 => None,
        1 => Some(KeyPath::String(name(input)?)),
        2 => Some(KeyPath::Sequence(
            (0..count(input)?).map(|_| name(input)).collect::<Option<_>>()?,
        )),
        _ => return None,
    })
}

fn key(input: &mut &[u8], depth: usize) -> Option<Rc<Key>> {
    if depth > 256 {
        return None;
    }
    Some(match u8::read(input)? {
        tag @ (0 | 1) => {
            let number = f64::from_bits(u64::read(input)?);
            if number.is_nan() {
                return None;
            }
            if tag == 0 {
                Key::create_number(number)
            } else {
                Key::create_date(number)
            }
        }
        2 => Key::create_string(ak::Utf16String::from_utf16(&name(input)?.0)),
        3 => Key::create_binary(bytes(input, 1)?.to_vec()),
        4 => Key::create_array(
            (0..count(input)?)
                .map(|_| key(input, depth + 1))
                .collect::<Option<_>>()?,
        ),
        _ => return None,
    })
}

fn convert(snapshot: &[u8]) -> Option<Vec<Write>> {
    let mut input = snapshot
        .strip_prefix(b"IDB\0\x01")
        .or_else(|| snapshot.strip_prefix(b"IDB\0\x02"))?;
    let mut database = PersistedDatabase {
        format: FORMAT,
        version: u64::read(&mut input)?,
        next_id: 1,
        object_stores: Vec::new(),
    };
    let mut stores = HashSet::new();
    let mut writes = Vec::new();
    for _ in 0..count(&mut input)? {
        let store_name = name(&mut input)?;
        if !stores.insert(store_name.clone()) {
            return None;
        }
        let key_path = path(&mut input)?;
        let generator = u64::read(&mut input)?;
        let mut store = PersistedObjectStore {
            id: database.next_id,
            name: store_name,
            key_path,
            key_generator: (generator != 0).then_some(generator),
            indexes: Vec::new(),
        };
        database.next_id += 1;
        // The old layout stored (index key, primary key) pairs. The current one stores
        // all the index keys with the primary record. No JavaScript runs on import.
        let mut records = BTreeMap::new();
        for _ in 0..count(&mut input)? {
            let primary = OrderedKey(key(&mut input, 0)?);
            let value = bytes(&mut input, 1)?;
            if records
                .insert(primary, (value, Vec::<PersistedIndexKeys>::new()))
                .is_some()
            {
                return None;
            }
        }
        let mut indexes = HashSet::new();
        for _ in 0..count(&mut input)? {
            let index_name = name(&mut input)?;
            let key_path = path(&mut input)??;
            let flags = u8::read(&mut input)?;
            if flags > 3 || !indexes.insert(index_name.clone()) {
                return None;
            }
            let id = database.next_id;
            database.next_id += 1;
            store.indexes.push(PersistedIndex {
                id,
                name: index_name,
                key_path,
                unique: flags & 1 != 0,
                multi_entry: flags & 2 != 0,
            });
            for _ in 0..count(&mut input)? {
                let index_key = key(&mut input, 0)?;
                let primary = OrderedKey(key(&mut input, 0)?);
                let (_, entries) = records.get_mut(&primary)?;
                if entries.last().is_none_or(|entry| entry.index != id) {
                    entries.push(PersistedIndexKeys {
                        index: id,
                        keys: Vec::new(),
                    });
                }
                entries.last_mut()?.keys.push(Rc::unwrap_or_clone(index_key));
            }
        }
        for (primary, (value, entries)) in records {
            writes.push(Write::Record {
                store: store.id,
                key: encode(primary.key().as_ref())?,
                value: Rc::new(value.to_vec()),
                index_keys: encode(&entries)?,
            });
        }
        database.object_stores.push(store);
    }
    if !input.is_empty() {
        return None;
    }
    writes.push(Write::Metadata(encode(&database)?));
    Some(writes)
}

pub(crate) fn import(persistence: &mut dyn Persistence, storage_key: &str, old_name: &[u8], snapshot: &[u8]) -> bool {
    let Some(name) = utf16(old_name) else {
        // An odd-length legacy UTF-16LE name cannot be decoded; skip this row
        // so one corrupt record does not abort the rest of the profile migration.
        return true;
    };
    let Some(database) = encode(&name) else {
        return false;
    };
    let writes = convert(snapshot).unwrap_or_else(|| {
        // Keep a malformed database under its original name as an unreadable format.
        // Backend::load will refuse to replace it, and site-data deletion still covers it.
        let mut preserved = b"DerpBirdLegacyIDB\0".to_vec();
        preserved.extend_from_slice(snapshot);
        vec![Write::Metadata(preserved)]
    });
    persistence.write(storage_key, &database, writes, false)
}

#[cfg(test)]
mod tests {
    use super::super::row_format::decode;
    use super::*;

    #[test]
    fn both_formats_reject_partial_rows_and_preserve_generators_and_indexes() {
        for version in [1, 2] {
            let mut input = b"IDB\0".to_vec();
            input.push(version);
            input.extend(27u64.to_le_bytes());
            input.extend(1u32.to_le_bytes()); // store count
            input.extend([1, 0, 0, 0, b'A', 0, 0]); // name, no key path
            input.extend(19u64.to_le_bytes());
            input.extend(1u32.to_le_bytes()); // record count
            let primary = [vec![0], 4.0f64.to_le_bytes().to_vec()].concat();
            input.extend(&primary);
            input.extend([3, 0, 0, 0, 7, 8, 9]);
            input.extend(1u32.to_le_bytes()); // index count
            input.extend([1, 0, 0, 0, b'B', 0, 1, 1, 0, 0, 0, b'x', 0, 2]);
            input.extend(1u32.to_le_bytes());
            input.extend([3, 2, 0, 0, 0, 8, 9]);
            input.extend(&primary);
            for end in 0..input.len() {
                assert!(convert(&input[..end]).is_none());
            }
            let writes = convert(&input).unwrap();
            let [
                Write::Record {
                    store,
                    value,
                    index_keys,
                    ..
                },
                Write::Metadata(metadata),
            ] = writes.as_slice()
            else {
                panic!("unexpected row count");
            };
            let db = decode::<PersistedDatabase>(metadata).unwrap();
            assert_eq!(db.version, 27);
            assert_eq!(db.next_id, 3);
            assert_eq!(db.object_stores[0].id, *store);
            assert_eq!(db.object_stores[0].key_generator, Some(19));
            assert!(db.object_stores[0].indexes[0].multi_entry);
            let entries = decode::<Vec<PersistedIndexKeys>>(index_keys).unwrap();
            assert_eq!(entries[0].index, db.object_stores[0].indexes[0].id);
            assert_eq!(entries[0].keys.len(), 1);
            assert_eq!(value.as_slice(), &[7, 8, 9]);
            input.push(0);
            assert!(convert(&input).is_none());
        }
    }
}
