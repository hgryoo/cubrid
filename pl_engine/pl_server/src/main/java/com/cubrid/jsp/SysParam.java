package com.cubrid.jsp;

import com.cubrid.jsp.data.CUBRIDPacker;
import com.cubrid.jsp.data.CUBRIDUnpacker;
import com.cubrid.jsp.protocol.PackableObject;
import com.cubrid.jsp.protocol.UnPackableObject;
import java.nio.charset.Charset;
import java.nio.charset.StandardCharsets;

public class SysParam implements UnPackableObject, PackableObject {

    // The server's parameters are found by name: their ids change when a parameter is added.
    public static final String ORACLE_STYLE_EMPTY_STRING = "oracle_style_empty_string";
    public static final String COMPAT_NUMERIC_DIVISION_SCALE = "compat_numeric_division_scale";
    public static final String INTL_NUMBER_LANG = "intl_number_lang";
    public static final String INTL_DATE_LANG = "intl_date_lang";
    public static final String INTL_COLLATION = "intl_collation";
    public static final String TIMEZONE = "timezone";
    public static final String ORACLE_COMPAT_NUMBER_BEHAVIOR = "oracle_compat_number_behavior";
    public static final String STORED_PROCEDURE_DUMP_ICODE = "stored_procedure_dump_icode";
    public static final String NUMERIC_EMPTY_STRING_AS_NULL = "numeric_empty_string_as_null";

    // PL session specific parameters
    public static final int PL_SESSION_PARAM_START = 100000;
    public static final int DBMS_OUTPUT_ID = PL_SESSION_PARAM_START;
    public static final String DBMS_OUTPUT = "dbms_output";

    // paramType
    public static final int PRM_TYPE_INTEGER = 0;
    public static final int PRM_TYPE_FLOAT = 1;
    public static final int PRM_TYPE_BOOLEAN = 2;
    public static final int PRM_TYPE_KEYWORD = 3;
    public static final int PRM_TYPE_BIGINT = 4;
    public static final int PRM_TYPE_STRING = 5;
    public static final int PRM_TYPE_INTEGER_LIST = 6;

    // codeset
    public static final int CODESET_ASCII = 0;
    public static final int CODESET_RAW_BITS = 1;
    public static final int CODESET_RAW_BYTES = 2;
    public static final int CODESET_ISO88591 = 3;
    public static final int CODESET_KSC5601_EUC = 4;
    public static final int CODESET_UTF8 = 5;

    public static Charset CHARSET_EUCKR = null;

    public static String getCodesetString(int codeset) {
        switch (codeset) {
            case CODESET_ASCII:
                return StandardCharsets.US_ASCII.toString();
            case CODESET_RAW_BITS:
            case CODESET_RAW_BYTES:
                break;
            case CODESET_ISO88591:
                return StandardCharsets.ISO_8859_1.toString();
            case CODESET_KSC5601_EUC:
                if (CHARSET_EUCKR == null) {
                    CHARSET_EUCKR = Charset.forName("EUC-KR");
                }
                return CHARSET_EUCKR.toString();
            default:
                break;
        }

        return "UTF-8"; // default
    }

    public static int getCodesetId(Charset charset) {
        if (charset.equals(StandardCharsets.US_ASCII)) {
            return CODESET_ASCII;
        } else if (charset.equals(StandardCharsets.ISO_8859_1)) {
            return CODESET_ISO88591;
        } else if (charset.equals(CHARSET_EUCKR)) {
            return CODESET_KSC5601_EUC;
        } else {
            return CODESET_UTF8;
        }
    }

    private int paramId;
    private String paramName;
    private int paramType;
    private String paramValue;

    public SysParam(int id, String name, int type, Object value) {
        this.paramId = id;
        this.paramName = name;
        this.paramType = type;

        switch (this.paramType) {
            case PRM_TYPE_INTEGER:
                setParamValueInteger((Integer) value);
                break;
            case PRM_TYPE_BOOLEAN:
                setParamValueBoolean((Boolean) value);
                break;
            case PRM_TYPE_FLOAT:
                setParamValueFloat((Float) value);
                break;
            case PRM_TYPE_STRING:
                setParamValueString((String) value);
                break;
        }
    }

    public SysParam(CUBRIDUnpacker unpacker) {
        unpack(unpacker);
    }

    public int getParamId() {
        return paramId;
    }

    public String getParamName() {
        return paramName;
    }

    public String getParamValue() {
        return paramValue;
    }

    public int getParamType() {
        return paramType;
    }

    public String toString() {
        return "SystemParameter [paramId="
                + paramId
                + ", paramName="
                + paramName
                + ", paramType="
                + paramType
                + ", paramValue="
                + paramValue
                + "]";
    }

    // setters
    public void setParamValueBoolean(boolean val) {
        this.paramValue = val ? "t" : "f";
    }

    public void setParamValueInteger(int val) {
        this.paramValue = Integer.toString(val);
    }

    public void setParamValueString(String val) {
        this.paramValue = val;
    }

    public void setParamValueFloat(float val) {
        this.paramValue = Float.toString(val);
    }

    // getters
    public boolean getParamValueBoolean() {
        return this.paramValue.equals("t");
    }

    public int getParamValueInteger() {
        return Integer.parseInt(this.paramValue);
    }

    public String getParamValueString() {
        return this.paramValue;
    }

    public float getParamValueFloat() {
        return Float.parseFloat(this.paramValue);
    }

    @Override
    public void unpack(CUBRIDUnpacker unpacker) {
        this.paramId = unpacker.unpackInt(); // paramId
        this.paramName = new String(unpacker.unpackCStringByteArray()); // paramName
        this.paramType = unpacker.unpackInt(); // paramType
        this.paramValue = new String(unpacker.unpackCStringByteArray());
    }

    @Override
    public void pack(CUBRIDPacker packer) {
        packer.packInt(this.paramId);
        packer.packString(this.paramName);
        packer.packInt(this.paramType);
        packer.packString(this.paramValue);
    }
}
