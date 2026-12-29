# SPDX-License-Identifier: GPL-2.0-only
"""Compile the signed upstream database as immutable initial firmware."""
import hashlib
from pathlib import Path
import sys
assert __debug__
basedir=Path(__file__).resolve().parent
out=Path(sys.argv[1])
path=out/'reg.c'
original=path.read_bytes()
assert hashlib.sha256(original).hexdigest()=='71c2cbe537b2c3cea9b83874be1a49a1e0f3ecb96c0b67667d8adcf9f710b2e1'
s=original.decode()
with (out/'c4-regdb.h').open('w') as f:
    print('/* Built from wireless-regdb 2026.05.30, ISC license in files/copyright. */',file=f)
    for suffix,name,sha in [
        ('','c4_initial_db','2fb33ca0074db573e05ef7dd50bb45b63c0ff98b7e852e1105ebad536fae8e6b'),
        ('.p7s','c4_initial_sig','c941c08f51c93e46722293b85631604c3740d86c3de0c75f79aef50d2e919179')]:
        data=(basedir/'files'/('regulatory.db'+suffix)).read_bytes()
        assert hashlib.sha256(data).hexdigest()==sha
        print('static const u8 '+name+'[] __aligned(8) = {',file=f)
        for i in range(0,len(data),16):
            print('    '+''.join('0x%02x,'%x for x in data[i:i+16]),file=f)
        print('};',file=f)
def change(key,value):
    global s
    assert s.count(key)==1,key
    s=s.replace(key,value)
change('MODULE_FIRMWARE("regulatory.db.p7s");','''MODULE_FIRMWARE("regulatory.db.p7s");
#include "c4-regdb.h"
static const struct firmware c4_signature = {
	.data = c4_initial_sig,
	.size = sizeof(c4_initial_sig),
};''')
key='if (request_firmware(&sig, "regulatory.db.p7s", &reg_fdev->dev))'
change(key,'''if (data == c4_initial_db && size == sizeof(c4_initial_db))
		sig = &c4_signature;
	else '''+key)
change('release_firmware(sig);','''if (sig != &c4_signature)
		release_firmware(sig);''')
tag='/* We always try to get an update for the static regdomain */'
change(tag,r'''/* Built-in firmware goes through the same upstream format, country
	 * and PKCS#7 checks as a firmware update. Keep external reload intact.
	 */
	if (!valid_regdb(c4_initial_db, sizeof(c4_initial_db))) {
		pr_err("C4 signed regulatory database rejected\n");
		free_regdb_keyring();
		faux_device_destroy(reg_fdev);
		return -EINVAL;
	}
	regdb = kmemdup(c4_initial_db, sizeof(c4_initial_db), GFP_KERNEL);
	if (!regdb) {
		free_regdb_keyring();
		faux_device_destroy(reg_fdev);
		return -ENOMEM;
	}
	pr_info("C4 signed regulatory database verified, %zu bytes\n",
		sizeof(c4_initial_db));

	'''+tag)
change('if (err == -ENOMEM) {\n\t\t\tfaux_device_destroy(reg_fdev);',
       '''if (err == -ENOMEM) {
			kfree(regdb);
			regdb = NULL;
			free_regdb_keyring();
			faux_device_destroy(reg_fdev);''')
assert s.count('verify_pkcs7_signature(')==1
assert s[s.index('static bool valid_regdb('):s.index('static int __init regulatory_init_db(')] == original.decode()[original.decode().index('static bool valid_regdb('):original.decode().index('static int __init regulatory_init_db(')]
path.write_text(s)
