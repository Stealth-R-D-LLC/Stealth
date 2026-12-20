#!/usr/bin/env python3
#
# linearize-data.py: Construct a linear, no-fork version of the chain.
#
# Copyright (c) 2013 The Bitcoin developers
# Copyright (c) 2016-2026 Stealth R&D LLC
# Distributed under the MIT/X11 software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
#
# The output is a plain sequence of blocks as they appear on disk:
#
#     netmagic (4 bytes) | length (4 bytes, LE) | block (length bytes)
#
# with no file header or trailer. So a bootstrap made from a hash list
# that starts at height N+1 can be appended to one that ends at height N,
# and the result is byte-identical to a bootstrap made from the full list.
#

import struct
import re
import os
import base64
import sys
import codecs
import argparse

from pyHash9 import hash9


# for config file parsing
TRUE_VALUES =  ('true', 'yes', 'TRUE', 'YES', 'True', 'Yes', 1, True)
FALSE_VALUES =  ('false', 'no', 'FALSE', 'NO', 'False', 'No', 0, False)

UPDATE_EVERY = 1000

settings = {}

def getTF(v):
  if v in TRUE_VALUES:
    return True
  if v in FALSE_VALUES:
    return False
  return None

def calc_hash_str(blk_hdr):
    # hash9 returns the hex digest as bytes
    return hash9(blk_hdr)

def get_block_hashes(settings):
    blkindex = []
    with open(settings['hashlist'], "r") as f:
        for line in f:
            line = line.rstrip()
            if line:
                blkindex.append(bytes(line, "utf-8"))

    print("Read %s hashes" % len(blkindex))

    return blkindex

def read_block(inF, settings):
    """
    Read one block record from inF at its current position.
    Returns (inhdr, rawblock, blk_hdr), or None at the end of the data
    in this file (end of file or zero padding).
    Raises ValueError on a bad magic number.
    """
    inhdr = inF.read(8)
    if (len(inhdr) < 8) or (inhdr[:4] == b"\0\0\0\0"):
        return None

    inMagic = inhdr[:4]
    if (inMagic != settings['netmagic']):
        raise ValueError("Invalid magic: 0x%s" %
                         base64.b16encode(inMagic).decode("ascii"))
    inLen = struct.unpack("<I", inhdr[4:])[0]
    rawblock = inF.read(inLen)
    blk_ver = struct.unpack("<i", rawblock[:4])[0]
    if blk_ver < 8:
        header_len = 80
    else:
        # qPoS added nHeight and nStakerID
        header_len = 88
    blk_hdr = rawblock[:header_len]
    return (inhdr, rawblock, blk_hdr)

# Make a lookup that facilitates random access
# because blocks on disk are not guaranteed to be in order.
def mklookup(settings, blkset):
    """
    settings: from linearize.cfg
    blkset: set of main chain block hashes from the hash list
    Returns dict of key: block hash, value: (filename, seek)
    """

    lookup = {}

    VERBOSE = settings['verbose']
    DO_PROGRESS = not settings['quiet']

    # blk0001.dat -> inFn=1, blk0002 -> inFn=2, etc
    inFn = 1
    # keeps track of blocks
    blkCount = 0
    while len(lookup) < len(blkset):
        fname = "%s/blk%04d.dat" % (settings['input'], inFn)
        if not os.path.isfile(fname):
            if inFn == 1:
                print("No such file: %s" % fname)
                sys.exit(1)
            break
        print("Input file: %s" % fname)
        with open(fname, "rb") as inF:
            while len(lookup) < len(blkset):
                position = (fname, inF.tell())
                try:
                    blk = read_block(inF, settings)
                except ValueError as e:
                    print("Read %s blocks" % blkCount)
                    print("%s in %s at %d, skipping the rest of the file" %
                          (e, fname, position[1]))
                    break
                if blk is None:
                    break
                blkCount += 1
                if DO_PROGRESS and ((blkCount % UPDATE_EVERY) == 0):
                    print("Read %s blocks" % blkCount, end="\r", flush=True,
                                                         file=sys.stderr)
                hash_str = calc_hash_str(blk[2])
                if hash_str not in blkset:
                    if VERBOSE:
                        print("Skipping unknown block: %s" %
                              hash_str.decode("utf-8"))
                    continue
                lookup[hash_str] = position
        inFn += 1

    print("Read %s blocks" % blkCount)

    return lookup


def copydata(settings, blkindex, blkset):
    """
    settings: from linearize.cfg
    blkindex: list of main chain block hashes in order
    blkset: set of the same hashes, for lookup
    """

    print("Making lookup")
    # random access to the blocks
    # key: block hash, value: (filename, seek)
    lookup = mklookup(settings, blkset)

    missing = [h for h in blkindex if h not in lookup]
    if missing:
        print("%d blocks from the hash list are not in %s, first: %s" %
              (len(missing), settings['input'], missing[0].decode("utf-8")))
        print("Aborting")
        sys.exit(1)

    print("Writing data")

    # open all the files you need to read data, won't be that many
    # key: filename, value: open file()
    fileset = {}

    outFname = settings['output_file']
    print("Output file: %s" % outFname)

    DO_PROGRESS = not settings['quiet']
    blkCount = 0
    with open(outFname, "wb") as outF:
        for hash_str in blkindex:
            fname, fpos = lookup[hash_str]
            if fname not in fileset:
                fileset[fname] = open(fname, "rb")
            inF = fileset[fname]

            inF.seek(fpos)
            try:
                blk = read_block(inF, settings)
            except ValueError as e:
                blk = None
            if blk is None:
                print("Wrote %s blocks" % blkCount)
                print("File \"%s\" changed. Aborting." % fname)
                sys.exit(1)
            (inhdr, rawblock, blk_hdr) = blk

            if calc_hash_str(blk_hdr) != hash_str:
                print("Wrote %s blocks" % blkCount)
                print("Block %s unexpectedly changed. Aborting" %
                      hash_str.decode("utf-8"))
                sys.exit(1)

            outF.write(inhdr)
            outF.write(rawblock)

            blkCount += 1
            if DO_PROGRESS and ((blkCount % UPDATE_EVERY) == 0):
                print("Wrote %s blocks" % blkCount, end="\r", flush=True,
                                                          file=sys.stderr)

    for inF in fileset.values():
        inF.close()

    print("Wrote %s blocks" % blkCount)

if __name__ == '__main__':
    parser = argparse.ArgumentParser(
        description="Construct a linear, no-fork version of the chain.")
    parser.add_argument("config", metavar="CONFIG-FILE",
        help="Configuration file (key=value format)")
    parser.add_argument("-H", "--hashlist", metavar="FILE",
        help="Path to the hash list file (overrides 'hashlist' in config)")
    parser.add_argument("-o", "--output_file", metavar="FILE",
        help="Path to the bootstrap file to write "
             "(overrides 'output_file' in config, default: bootstrap.dat)")
    parser.add_argument("-c", "--chain_id", metavar="HEX",
        help="64-character hex hash of a block that must be in the "
             "hash list (overrides 'chain_id' in config)")
    parser.add_argument("-q", "--quiet", action="store_true", default=False,
        help="Suppress progress output to stderr (default: show progress)")
    args = parser.parse_args()

    # Validate --chain_id if provided
    if args.chain_id is not None:
        if not re.fullmatch(r'[0-9a-fA-F]{64}', args.chain_id):
            parser.error("--chain_id must be exactly 64 hexadecimal characters")

    with open(args.config) as f:
        for line in f:
            # skip comment lines
            m = re.search(r'^\s*#', line)
            if m:
                continue

            # parse key=value lines
            m = re.search(r'^(\w+)\s*=\s*(\S.*)$', line)
            if m is None:
                continue
            settings[m.group(1)] = m.group(2).strip()

    # Apply CLI overrides (take precedence over config file values)
    if args.hashlist is not None:
        settings['hashlist'] = args.hashlist
    if args.output_file is not None:
        settings['output_file'] = args.output_file
    if args.chain_id is not None:
        settings['chain_id'] = args.chain_id
    settings['quiet'] = args.quiet

    if 'netmagic' not in settings:
        settings['netmagic'] = '70352205'
    if 'input' not in settings:
        settings['input'] = 'input'
    if 'output_file' not in settings:
        settings['output_file'] = 'bootstrap.dat'
    if 'hashlist' not in settings:
        print("Missing required configuration option \"hashlist\" "
              "(set in config or via -H/--hashlist)")
        sys.exit(1)
    if 'verbose' in settings:
        settings['verbose'] = getTF(settings['verbose'])
        if settings['verbose'] is None:
            print("Value for \"verbose\" setting should be \"true\"/\"false\"")
            sys.exit(1)
    else:
        settings['verbose'] = False

    settings['netmagic'] = codecs.decode(settings['netmagic'], 'hex')

    blkindex = get_block_hashes(settings)
    print("Length of block index: %d" % len(blkindex))
    blkset = set(blkindex)
    if len(blkset) != len(blkindex):
        print("The hash list has duplicate hashes, exiting")
        sys.exit(1)

    if "chain_id" in settings:
        chain_id = settings['chain_id']
        print(f"Chain ID: {chain_id}")
        chain_id_bytes = bytes(chain_id.lower(), "utf-8")
        if chain_id_bytes not in blkset:
            print("Chain ID is not in the hash list, exiting")
            sys.exit(1)
    else:
        print("WARNING: No chain ID provided, not verifying")

    copydata(settings, blkindex, blkset)
