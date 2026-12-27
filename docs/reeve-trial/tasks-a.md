Write three programs in Reeve.

## 1. Moving stock
Table `stock(warehouse text, sku text, qty int)`, key (warehouse, sku). Table `moves(id bigint generated always as identity, src text, dst text, sku text, qty int, at timestamptz)`.
A public function gets a document: a source, a destination, a list of items (sku, qty) and a remark that may be missing. It moves all items or none. If the source has too little of something, the caller must learn of every such sku at once, with what is there and what was wanted. A row may not exist yet at the destination. It returns the new ids of `moves` and the number of pieces moved. Write a second function that tries a list of such documents one after the other, where one that fails does not stop the others, and returns for each whether it went and why not. One test for each.

## 2. Parts
Table `part_of(whole text, part text, n int)`: a whole has n pieces of a part directly, to any depth. Table `prices(part text, price numeric, at timestamptz)`, many rows a part; the latest one counts. Some parts have no price.
Write: (a) a reusable function that makes, of any relation with a column `at` and a key column whose name is `part`, the relation of the latest rows; (b) all parts that a whole contains at any depth, direct or not; (c) a function that says for a list of wholes (an array of texts) which parts without a price are in them, as an array of documents {whole, missing: [..]}, wholes with nothing missing left out; (d) a function that gets the name of another table of the same form as `part_of` and does (c) on it.

## 3. Library
An actor for one library. Books are lent to a reader for 14 days. Two days before the end the reader gets a letter, at the end another one, and then one every week until the book is back. A book that is lent cannot be lent again; who tries is put on a waiting list, and when the book is back the first who waits gets a letter that it is there. A fee of 0.50 for each day late is charged by a service `cashier` when the book comes back; it must not be charged twice, and if it is not known whether it was charged, a person at the library has to be told by mail. Addresses of readers are in the database's table `readers(id int, email text)`. From outside one can see by SQL what is lent now. Outside the actor: a public function that lends a book, given the library's reference.
