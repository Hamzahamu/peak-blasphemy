# AC IV (010044700DEB0000) registered cuts, transcribed from the stock tool
# IPA's dm/main.cuts.tsv (build 85f5d5ab...). Original bytes are asserted by
# patch_nso.py before rewriting; a mismatch aborts.

CUTS = {
    '85f5d5ab6187f60289071e09d41163e2': [
        (0xacc6b4,
         'a1d8a10ea2fc210e21dc222ea2fc210ec0d4250e7f1201b9aa3240fd21dc222e09dc212e',
         'c0d4250e7f1201b9aa3240fd09fc252e41f4010f29c5a10e1f2003d51f2003d51f2003d5',
         'physics rotation sub-steps: at most 4 (the array at object+0x10 holds 4; a 5th overwrote its count at +0x110 and crashed at main+0x949950)'),
    ],
}
