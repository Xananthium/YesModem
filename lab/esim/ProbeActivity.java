package nomodem.listener;

import android.app.Activity;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.telephony.CellIdentityCdma;
import android.telephony.CellIdentityGsm;
import android.telephony.CellIdentityLte;
import android.telephony.CellIdentityNr;
import android.telephony.CellIdentityWcdma;
import android.telephony.CellInfo;
import android.telephony.CellInfoCdma;
import android.telephony.CellInfoGsm;
import android.telephony.CellInfoLte;
import android.telephony.CellInfoNr;
import android.telephony.CellInfoWcdma;
import android.telephony.CellSignalStrengthCdma;
import android.telephony.CellSignalStrengthGsm;
import android.telephony.CellSignalStrengthLte;
import android.telephony.CellSignalStrengthNr;
import android.telephony.CellSignalStrengthWcdma;
import android.telephony.PhoneStateListener;
import android.telephony.TelephonyManager;
import android.util.Log;

import android.se.omapi.Channel;
import android.se.omapi.SEService;

import java.util.List;

/**
 * Headless bench probe: dumps unmasked cell identity to logcat and pokes
 * OMAPI for an eSE1 basic channel. No UI. Work starts in onCreate.
 */
public class ProbeActivity extends Activity {

    static final String TAG_CELL = "NOMODEM_CELL";
    static final String TAG_SE = "NOMODEM_SE";
    static final String GP_CARD_MANAGER_AID = "A00000005F02FFFFFF4401";

    private TelephonyManager tm;
    private SEService seService;   // keep bound for the run

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Log.i(TAG_CELL, "probe start pkg=" + getPackageName()
                + " sdk=" + android.os.Build.VERSION.SDK_INT);

        tm = (TelephonyManager) getSystemService(TELEPHONY_SERVICE);

        final PhoneStateListener psl = new PhoneStateListener() {
            @Override
            public void onCellInfoChanged(List<CellInfo> cellInfo) {
                dumpCells("onCellInfoChanged", cellInfo);
            }

            @Override
            public void onSignalStrengthsChanged(
                    android.telephony.SignalStrength signalStrength) {
                Log.i(TAG_CELL, "SIGNAL " + signalStrength);
            }
        };
        try {
            tm.listen(psl, PhoneStateListener.LISTEN_CELL_INFO
                    | PhoneStateListener.LISTEN_SIGNAL_STRENGTHS);
        } catch (SecurityException e) {
            // Fence intel: the push listener demands more than READ_PHONE_STATE.
            Log.e(TAG_CELL, "listen() denied: " + e.getMessage(), e);
        }

        dumpCells("initial", safeGetAllCellInfo());
        new Thread(this::trySecureElement, "nomodem-se").start();

        // Periodic re-dump so a bench run sees samples even without callbacks.
        final Handler h = new Handler(Looper.getMainLooper());
        final int[] n = {0};
        h.postDelayed(new Runnable() {
            @Override
            public void run() {
                dumpCells("poll#" + (++n[0]), safeGetAllCellInfo());
                if (n[0] < 20) h.postDelayed(this, 2000);
            }
        }, 2000);
    }

    java.util.List<CellInfo> safeGetAllCellInfo() {
        try {
            return tm.getAllCellInfo();
        } catch (SecurityException e) {
            // Fence intel: which permission this build really demands.
            Log.e(TAG_CELL, "getAllCellInfo denied: " + e.getClass().getName()
                    + ": " + e.getMessage());
            return null;
        }
    }

    void dumpCells(String source, List<CellInfo> infos) {
        if (infos == null) {
            Log.w(TAG_CELL, source + " getAllCellInfo=null (permission? radio off?)");
            return;
        }
        if (infos.isEmpty()) {
            Log.w(TAG_CELL, source + " getAllCellInfo=[] (READ_PHONE_STATE granted?)");
            return;
        }
        for (CellInfo ci : infos) {
            try {
                if (ci instanceof CellInfoLte) {
                    CellIdentityLte id = ((CellInfoLte) ci).getCellIdentity();
                    CellSignalStrengthLte s = ((CellInfoLte) ci).getCellSignalStrength();
                    Log.i(TAG_CELL, source + " LTE"
                            + (ci.isRegistered() ? " SERVED" : "")
                            + " PCI=" + id.getPci()
                            + " TAC=" + id.getTac()
                            + (android.os.Build.VERSION.SDK_INT >= 29
                                    ? " EARFCN=" + id.getEarfcn() : "")
                            + " BANDS=" + java.util.Arrays.toString(id.getBands())
                            + " MCC=" + id.getMccString() + " MNC=" + id.getMncString()
                            + " RSSI=" + s.getRssi() + "dBm RSRP=" + s.getRsrp()
                            + " RSRQ=" + s.getRsrq());
                } else if (ci instanceof CellInfoNr) {
                    CellIdentityNr id = (CellIdentityNr)
                            ((CellInfoNr) ci).getCellIdentity();
                    CellSignalStrengthNr s = (CellSignalStrengthNr)
                            ((CellInfoNr) ci).getCellSignalStrength();
                    Log.i(TAG_CELL, source + " NR"
                            + (ci.isRegistered() ? " SERVED" : "")
                            + " PCI=" + id.getPci()
                            + (android.os.Build.VERSION.SDK_INT >= 29
                                    ? " TAC=" + id.getTac() : "")
                            + (android.os.Build.VERSION.SDK_INT >= 30
                                    ? " NRARFCN=" + id.getNrarfcn() : "")
                            + " BANDS=" + java.util.Arrays.toString(id.getBands())
                            + " MCC=" + id.getMccString() + " MNC=" + id.getMncString()
                            + " SS-RSRP=" + s.getSsRsrp() + "dBm SS-RSRQ="
                            + s.getSsRsrq() + " SS-SINR=" + s.getSsSinr());
                } else if (ci instanceof CellInfoGsm) {
                    CellIdentityGsm id = ((CellInfoGsm) ci).getCellIdentity();
                    CellSignalStrengthGsm s = ((CellInfoGsm) ci).getCellSignalStrength();
                    Log.i(TAG_CELL, source + " GSM"
                            + (ci.isRegistered() ? " SERVED" : "")
                            + " ARFCN=" + id.getArfcn()
                            + " LAC=" + id.getLac() + " BSC=" + id.getBsic()
                            + " MCC=" + id.getMccString() + " MNC=" + id.getMncString()
                            + " RSSI=" + s.getRssi() + "dBm");
                } else if (ci instanceof CellInfoWcdma) {
                    CellIdentityWcdma id = ((CellInfoWcdma) ci).getCellIdentity();
                    CellSignalStrengthWcdma s =
                            ((CellInfoWcdma) ci).getCellSignalStrength();
                    Log.i(TAG_CELL, source + " WCDMA"
                            + (ci.isRegistered() ? " SERVED" : "")
                            + " PSC=" + id.getPsc()
                            + " LAC=" + id.getLac()
                            + " UARFCN=" + id.getUarfcn()
                            + " MCC=" + id.getMccString() + " MNC=" + id.getMncString()
                            + " RSSI=" + s.getDbm() + "dBm");
                } else if (ci instanceof CellInfoCdma) {
                    CellIdentityCdma id = ((CellInfoCdma) ci).getCellIdentity();
                    CellSignalStrengthCdma s =
                            ((CellInfoCdma) ci).getCellSignalStrength();
                    Log.i(TAG_CELL, source + " CDMA"
                            + (ci.isRegistered() ? " SERVED" : "")
                            + " NETID=" + id.getNetworkId() + " SYSID=" + id.getSystemId()
                            + " BASestationID=" + id.getBasestationId()
                            + " LAT=" + id.getLatitude() + " LON=" + id.getLongitude()
                            + " RSSI=" + s.getCdmaDbm() + "dBm");
                } else {
                    Log.i(TAG_CELL, source + " UNKNOWN " + ci);
                }
            } catch (Exception e) {
                Log.e(TAG_CELL, source + " decode-fail " + ci + " : " + e, e);
            }
        }
    }

    void trySecureElement() {
        try {
            final Object lock = new Object();
            final boolean[] connected = {false};
            Handler h = new Handler(Looper.getMainLooper());
            seService = new SEService(this, h::post, new SEService.OnConnectedListener() {
                @Override
                public void onConnected() {
                    synchronized (lock) {
                        connected[0] = seService != null && seService.isConnected();
                        lock.notifyAll();
                    }
                }
            });
            synchronized (lock) {
                long deadline = System.currentTimeMillis() + 5000;
                while (!connected[0] && System.currentTimeMillis() < deadline) {
                    lock.wait(500);
                }
            }
            if (!connected[0]) {
                Log.w(TAG_SE, "SEService connect TIMEOUT after 5s (isConnected=false)");
                return;
            }
            android.se.omapi.Reader[] readers = seService.getReaders();
            StringBuilder sb = new StringBuilder();
            if (readers != null) for (android.se.omapi.Reader r : readers) {
                sb.append(r.getName()).append("(present=")
                        .append(r.isSecureElementPresent()).append(") ");
            }
            Log.i(TAG_SE, "SEService connected. readers=[" + sb.toString().trim() + "]");

            android.se.omapi.Reader ese = null;
            if (readers != null) for (android.se.omapi.Reader r : readers) {
                String n = r.getName();
                if (n != null && n.toUpperCase().contains("ESE")) { ese = r; break; }
            }
            if (ese == null) {
                Log.w(TAG_SE, "no eSE reader found among readers above");
                return;
            }
            Log.i(TAG_SE, "using reader \"" + ese.getName()
                    + "\" secureElementPresent=" + ese.isSecureElementPresent());
            android.se.omapi.Session session = ese.openSession();
            Log.i(TAG_SE, "openSession OK ATR=" + bytesToHex(session.getATR()));
            Channel basic = session.openBasicChannel(hexToBytes(GP_CARD_MANAGER_AID));
            Log.i(TAG_SE, "openBasicChannel(AID=" + GP_CARD_MANAGER_AID + ") OK"
                    + " basicChannel=" + basic.isBasicChannel());
            Log.i(TAG_SE, "select response (SW) = "
                    + bytesToHex(basic.getSelectResponse()));
            try { basic.close(); } catch (Exception ignored) { }
            try { session.close(); } catch (Exception ignored) { }
        } catch (SecurityException e) {
            Log.e(TAG_SE, "SecurityException: " + e.getMessage(), e);
        } catch (Exception e) {
            Log.e(TAG_SE, e.getClass().getName() + ": " + e.getMessage(), e);
        }
    }

    static byte[] hexToBytes(String hex) {
        int n = hex.length() / 2;
        byte[] out = new byte[n];
        for (int i = 0; i < n; i++) {
            out[i] = (byte) Integer.parseInt(hex.substring(2 * i, 2 * i + 2), 16);
        }
        return out;
    }

    static String bytesToHex(byte[] b) {
        if (b == null) return "null";
        StringBuilder sb = new StringBuilder();
        for (byte x : b) sb.append(String.format("%02X", x));
        return sb.toString();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (seService != null) {
            try { seService.shutdown(); } catch (Exception ignored) { }
            seService = null;
        }
    }
}
