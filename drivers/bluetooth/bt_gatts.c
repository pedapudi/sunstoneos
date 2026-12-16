#include "bt_gatts.h"

/* Core 5.4, Vol 3 Part F §§3.3.1, 3.4 and Part G §§3.1–3.3. */
enum {
    ATT_ERROR = 0x01, ATT_FIND_INFO = 0x04, ATT_FIND_VALUE = 0x06, ATT_READ_TYPE = 0x08,
    ATT_READ = 0x0a, ATT_READ_BLOB = 0x0c, ATT_READ_GROUP = 0x10, ATT_WRITE = 0x12,
    ATT_CONFIRM = 0x1e, ATT_COMMAND = 0x40, ATT_WRITE_COMMAND = 0x52,
};
enum {
    INVALID_HANDLE = 0x01, READ_NOT_PERMITTED = 0x02, WRITE_NOT_PERMITTED = 0x03,
    INVALID_PDU = 0x04, INSUFFICIENT_AUTHENTICATION = 0x05, REQUEST_NOT_SUPPORTED = 0x06,
    INVALID_OFFSET = 0x07, ATTRIBUTE_NOT_FOUND = 0x0a, INVALID_VALUE_LENGTH = 0x0d,
    INSUFFICIENT_ENCRYPTION = 0x0f, UNSUPPORTED_GROUP = 0x10, VALUE_NOT_ALLOWED = 0x13,
};

static const uint8_t primary_uuid[] = {0x00, 0x28};
static const uint8_t secondary_uuid[] = {0x01, 0x28};
static const uint8_t characteristic_uuid[] = {0x03, 0x28};
static const uint8_t ccc_uuid[] = {0x02, 0x29};

static unsigned get16(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static void put16(uint8_t *p, unsigned value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static unsigned minimum(unsigned a, unsigned b)
{
    return a < b ? a : b;
}

static void copy(uint8_t *to, const uint8_t *from, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
        to[i] = from[i];
}

static int equal(const uint8_t *a, const uint8_t *b, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static int uuid_equal(const uint8_t *a, unsigned an, const uint8_t *b, unsigned bn)
{
    static const uint8_t base_prefix[12] = {0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00};
    if (an == bn)
        return equal(a, b, an);
    const uint8_t *short_uuid = an == 2 ? a : b;
    const uint8_t *long_uuid = an == 16 ? a : b;
    return equal(long_uuid, base_prefix, sizeof(base_prefix)) &&
           equal(long_uuid + sizeof(base_prefix), short_uuid, 2) &&
           !long_uuid[14] && !long_uuid[15];
}

static int supported_uuid(const struct ss_ble_attribute *a)
{
    return a->uuid_length == 2 || a->uuid_length == 16;
}

static unsigned ccc_mask(const struct ss_ble_attribute *value)
{
    return (value->properties & (SS_BLE_PROP_NOTIFY | SS_BLE_PROP_INDICATE)) >> 4;
}

int bt_gatts_validate(const struct ss_ble_attribute *attrs, unsigned count)
{
    const unsigned allowed = SS_BLE_PROP_READ | SS_BLE_PROP_WRITE_COMMAND | SS_BLE_PROP_WRITE |
                             SS_BLE_PROP_NOTIFY | SS_BLE_PROP_INDICATE;
    if (!count)
        return 1;
    if (!attrs || count > UINT16_MAX || attrs[0].kind != SS_BLE_PRIMARY)
        return 0;
    for (unsigned i = 0; i < count; ++i) {
        const struct ss_ble_attribute *a = &attrs[i];
        if (a->read_security > SS_BLE_AUTHENTICATED || a->write_security > SS_BLE_AUTHENTICATED)
            return 0;
        switch (a->kind) {
        case SS_BLE_PRIMARY:
            if (!supported_uuid(a))
                return 0;
            break;
        case SS_BLE_CHARACTERISTIC:
            if (i + 1 == count || attrs[i + 1].kind != SS_BLE_VALUE)
                return 0;
            break;
        case SS_BLE_VALUE: {
            if (!i || attrs[i - 1].kind != SS_BLE_CHARACTERISTIC || !supported_uuid(a) ||
                !a->properties || (a->properties & ~allowed) || a->capacity > SS_BLE_VALUE_MAX)
                return 0;
            if (ccc_mask(a) && (i + 1 == count || attrs[i + 1].kind != SS_BLE_CCC))
                return 0;
            if (a->deferred) {
                if (a->length || a->data || (a->properties & SS_BLE_PROP_WRITE_COMMAND))
                    return 0;
            } else if ((!a->length && (a->properties & (SS_BLE_PROP_READ | SS_BLE_PROP_WRITE |
                                                       SS_BLE_PROP_WRITE_COMMAND))) ||
                       (a->length && *a->length > a->capacity) || (a->capacity && !a->data)) {
                return 0;
            }
            break;
        }
        case SS_BLE_CCC:
            if (!i || attrs[i - 1].kind != SS_BLE_VALUE || !ccc_mask(&attrs[i - 1]))
                return 0;
            break;
        case SS_BLE_DESCRIPTOR:
            if (!i || (attrs[i - 1].kind != SS_BLE_VALUE && attrs[i - 1].kind != SS_BLE_CCC &&
                       attrs[i - 1].kind != SS_BLE_DESCRIPTOR) || !supported_uuid(a) || a->properties || a->deferred ||
                a->capacity > SS_BLE_VALUE_MAX || !a->length || *a->length > a->capacity || (a->capacity && !a->data))
                return 0;
            break;
        default:
            return 0;
        }
    }
    return 1;
}

static unsigned security_error(unsigned required, unsigned reached)
{
    if (required <= reached)
        return 0;
    return required == SS_BLE_AUTHENTICATED ? INSUFFICIENT_AUTHENTICATION : INSUFFICIENT_ENCRYPTION;
}

static unsigned read_error(const struct ss_ble_attribute *a, unsigned security)
{
    if (a->kind == SS_BLE_VALUE && !(a->properties & SS_BLE_PROP_READ))
        return READ_NOT_PERMITTED;
    if (a->kind != SS_BLE_CCC && a->kind != SS_BLE_VALUE && a->kind != SS_BLE_DESCRIPTOR)
        return 0;
    return security_error(a->read_security, security);
}

static const uint8_t *attribute_type(const struct ss_ble_attribute *a, unsigned *length)
{
    *length = 2;
    switch (a->kind) {
    case SS_BLE_PRIMARY:
        return primary_uuid;
    case SS_BLE_CHARACTERISTIC:
        return characteristic_uuid;
    case SS_BLE_CCC:
        return ccc_uuid;
    default:
        *length = a->uuid_length;
        return a->uuid;
    }
}

/* The caller checks read permissions before reading a value. */
static const uint8_t *attribute_value(const struct ss_ble_attribute *a, unsigned handle, const uint8_t *ccc,
                                      unsigned *length, uint8_t temporary[19])
{
    switch (a->kind) {
    case SS_BLE_PRIMARY:
        *length = a->uuid_length;
        return a->uuid;
    case SS_BLE_CHARACTERISTIC:
        temporary[0] = a[1].properties;
        put16(temporary + 1, handle + 1);
        copy(temporary + 3, a[1].uuid, a[1].uuid_length);
        *length = 3u + a[1].uuid_length;
        return temporary;
    case SS_BLE_CCC:
        put16(temporary, ccc[handle - 1]);
        *length = 2;
        return temporary;
    default:
        *length = *a->length;
        return a->data;
    }
}

static unsigned group_end(const struct ss_ble_attribute *attrs, unsigned count, unsigned handle)
{
    /* The next service declaration ends this group even when it lies outside the requested range. */
    while (handle < count && attrs[handle].kind != SS_BLE_PRIMARY)
        ++handle;
    return handle;
}

static void error_response(struct bt_gatts_result *r, unsigned op, unsigned handle, unsigned error)
{
    if (op & ATT_COMMAND) {
        r->action = BT_GATTS_IGNORE;
        return;
    }
    r->pdu[0] = ATT_ERROR;
    r->pdu[1] = (uint8_t)op;
    put16(r->pdu + 2, handle);
    r->pdu[4] = (uint8_t)error;
    r->length = 5;
}

static void read_handle(const struct ss_ble_attribute *a, const uint8_t *ccc, unsigned mtu, unsigned op,
                        unsigned handle, unsigned offset, unsigned security, struct bt_gatts_result *r)
{
    unsigned error = read_error(a, security);
    if (!error && a->kind == SS_BLE_VALUE && a->deferred) {
        r->action = BT_GATTS_READ_DEFERRED;
        r->handle = handle;
        r->offset = offset;
        return;
    }
    if (!error) {
        uint8_t temporary[19];
        unsigned length;
        const uint8_t *value = attribute_value(a, handle, ccc, &length, temporary);
        if (offset <= length) {
            unsigned part = minimum(length - offset, mtu - 1);
            r->pdu[0] = (uint8_t)(op + 1);
            if (part)
                copy(r->pdu + 1, value + offset, part);
            r->length = 1 + part;
            return;
        }
        error = INVALID_OFFSET;
    }
    error_response(r, op, handle, error);
}

static void find_info(const struct ss_ble_attribute *attrs, unsigned start, unsigned end, unsigned mtu,
                      struct bt_gatts_result *r)
{
    unsigned size = 2, uuid_size = 0;
    for (unsigned h = start; h <= end; ++h) {
        unsigned length;
        const uint8_t *type = attribute_type(&attrs[h - 1], &length);
        if ((uuid_size && uuid_size != length) || size + 2 + length > mtu)
            break;
        uuid_size = length;
        put16(r->pdu + size, h);
        copy(r->pdu + size + 2, type, length);
        size += 2 + length;
    }
    if (uuid_size) {
        r->pdu[0] = ATT_FIND_INFO + 1;
        r->pdu[1] = uuid_size == 2 ? 1 : 2;
        r->length = size;
    }
}

static void find_value(const struct ss_ble_attribute *attrs, unsigned count, const uint8_t *ccc, unsigned start,
                       unsigned end, unsigned mtu, const uint8_t *p, unsigned n, unsigned security, struct bt_gatts_result *r)
{
    unsigned size = 1;
    for (unsigned h = start; h <= end && size + 4 <= mtu; ++h) {
        const struct ss_ble_attribute *a = &attrs[h - 1];
        unsigned type_length;
        const uint8_t *type = attribute_type(a, &type_length);
        if (!uuid_equal(type, type_length, p + 5, 2) || read_error(a, security) || a->deferred)
            continue;
        uint8_t temporary[19];
        unsigned length;
        const uint8_t *value = attribute_value(a, h, ccc, &length, temporary);
        if (length != n - 7 || !equal(value, p + 7, length))
            continue;
        put16(r->pdu + size, h);
        put16(r->pdu + size + 2, a->kind == SS_BLE_PRIMARY ? group_end(attrs, count, h) : h);
        size += 4;
    }
    if (size > 1) {
        r->pdu[0] = ATT_FIND_VALUE + 1;
        r->length = size;
    }
}

static void read_range(const struct ss_ble_attribute *attrs, unsigned count, const uint8_t *ccc, unsigned start,
                       unsigned end, unsigned mtu, const uint8_t *p, unsigned n, unsigned security, struct bt_gatts_result *r)
{
    unsigned op = p[0], uuid_length = n - 5, header = op == ATT_READ_GROUP ? 4 : 2;
    if (op == ATT_READ_GROUP && !uuid_equal(p + 5, uuid_length, primary_uuid, 2)) {
        /* GATT also defines secondary services as a grouping type. This table contains primary services. */
        if (!uuid_equal(p + 5, uuid_length, secondary_uuid, 2))
            error_response(r, op, start, UNSUPPORTED_GROUP);
        return;
    }
    unsigned size = 2, first_length = 0;
    for (unsigned h = start; h <= end; ++h) {
        const struct ss_ble_attribute *a = &attrs[h - 1];
        unsigned type_length;
        const uint8_t *type = attribute_type(a, &type_length);
        if (!uuid_equal(type, type_length, p + 5, uuid_length))
            continue;
        unsigned error = read_error(a, security);
        if (error) {
            if (size == 2)
                error_response(r, op, h, error);
            break;
        }
        if (a->kind == SS_BLE_VALUE && a->deferred) {
            if (size == 2) {
                r->action = BT_GATTS_READ_DEFERRED;
                r->handle = h;
            }
            break;
        }
        uint8_t temporary[19];
        unsigned length;
        const uint8_t *value = attribute_value(a, h, ccc, &length, temporary);
        unsigned part = minimum(length, minimum(mtu - 2 - header, UINT8_MAX - header));
        if ((size > 2 && length != first_length) || size + header + part > mtu)
            break;
        first_length = length;
        put16(r->pdu + size, h);
        if (op == ATT_READ_GROUP)
            put16(r->pdu + size + 2, group_end(attrs, count, h));
        copy(r->pdu + size + header, value, part);
        r->pdu[1] = (uint8_t)(header + part);
        size += header + part;
    }
    if (size > 2) {
        r->pdu[0] = (uint8_t)(op + 1);
        r->length = size;
    }
}

static unsigned write_error(const struct ss_ble_attribute *a, const uint8_t *p, unsigned length, unsigned security)
{
    if (a->kind == SS_BLE_VALUE) {
        unsigned prop = p[0] == ATT_WRITE_COMMAND ? SS_BLE_PROP_WRITE_COMMAND : SS_BLE_PROP_WRITE;
        if (!(a->properties & prop))
            return WRITE_NOT_PERMITTED;
    } else if (a->kind != SS_BLE_CCC || p[0] == ATT_WRITE_COMMAND) {
        return WRITE_NOT_PERMITTED;
    }
    unsigned error = security_error(a->write_security, security);
    if (error)
        return error;
    if (a->kind == SS_BLE_VALUE)
        return length > a->capacity ? INVALID_VALUE_LENGTH : 0;
    if (length != 2)
        return INVALID_VALUE_LENGTH;
    return get16(p + 3) & ~ccc_mask(a - 1) ? VALUE_NOT_ALLOWED : 0;
}

static void write_value(const struct ss_ble_attribute *a, unsigned handle, const uint8_t *p,
                        unsigned length, unsigned security, struct bt_gatts_result *r)
{
    unsigned error = write_error(a, p, length, security);
    if (error) {
        error_response(r, p[0], handle, error);
        return;
    }
    r->handle = handle;
    if (a->kind == SS_BLE_VALUE && a->deferred) {
        r->action = BT_GATTS_WRITE_DEFERRED;
        return;
    }
    r->action = a->kind == SS_BLE_CCC ? BT_GATTS_CCC : BT_GATTS_WRITE;
    if (p[0] == ATT_WRITE) {
        r->pdu[0] = ATT_WRITE + 1;
        r->length = 1;
    }
}

void bt_gatts_request(const struct ss_ble_attribute *attrs, unsigned count, const uint8_t *ccc,
                      unsigned mtu, unsigned security, const uint8_t *p, size_t n, struct bt_gatts_result *r)
{
    r->action = BT_GATTS_REPLY;
    r->handle = r->offset = r->length = 0;
    if (!n || p[0] == ATT_CONFIRM) {
        r->action = BT_GATTS_IGNORE;
        return;
    }
    /* The input store is sized for the offered MTU, which can exceed the negotiated MTU. */
    unsigned op = p[0], handle = n >= 3 ? get16(p + 1) : 0;
    if (n > mtu) {
        error_response(r, op, 0, INVALID_PDU);
        return;
    }
    switch (op) {
    case ATT_READ:
    case ATT_READ_BLOB:
    case ATT_WRITE:
    case ATT_WRITE_COMMAND:
        if ((op == ATT_READ && n != 3) || (op == ATT_READ_BLOB && n != 5) || n < 3) {
            error_response(r, op, 0, INVALID_PDU);
        } else if (!handle || handle > count) {
            error_response(r, op, handle, INVALID_HANDLE);
        } else if (op == ATT_READ || op == ATT_READ_BLOB) {
            read_handle(&attrs[handle - 1], ccc, mtu, op, handle, n == 5 ? get16(p + 3) : 0, security, r);
        } else {
            write_value(&attrs[handle - 1], handle, p, (unsigned)n - 3, security, r);
        }
        return;
    case ATT_FIND_INFO:
    case ATT_FIND_VALUE:
    case ATT_READ_TYPE:
    case ATT_READ_GROUP: {
        if ((op == ATT_FIND_INFO && n != 5) || (op == ATT_FIND_VALUE && n < 7) ||
            ((op == ATT_READ_TYPE || op == ATT_READ_GROUP) && n != 7 && n != 21)) {
            error_response(r, op, 0, INVALID_PDU);
            return;
        }
        unsigned end = get16(p + 3);
        if (!handle || handle > end) {
            error_response(r, op, handle, INVALID_HANDLE);
            return;
        }
        end = minimum(end, count);
        if (op == ATT_FIND_INFO)
            find_info(attrs, handle, end, mtu, r);
        else if (op == ATT_FIND_VALUE)
            find_value(attrs, count, ccc, handle, end, mtu, p, (unsigned)n, security, r);
        else
            read_range(attrs, count, ccc, handle, end, mtu, p, (unsigned)n, security, r);
        if (!r->length && r->action == BT_GATTS_REPLY)
            error_response(r, op, handle, ATTRIBUTE_NOT_FOUND);
        return;
    }
    default:
        error_response(r, op, 0, REQUEST_NOT_SUPPORTED);
    }
}
