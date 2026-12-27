package nomodem.listener;

import android.app.Activity;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.se.omapi.Channel;
import android.se.omapi.Reader;
import android.se.omapi.SEService;
import android.se.omapi.Session;

/** Bounded eUICC/GlobalPlatform path probe. Only SELECT and GET DATA are sent. */
public class KeyProbeActivity extends Activity {
    static final String TAG = "YESMODEM_KEY";
    static final String[] AIDS = {
        "A000000151000000", "A00000015141434C00", "A00000015152455300",
        "A00000015143534300", "A0000001514F4D4100", "A000000151524C4100",
        "A0000000554D0101", "A0000000554455322E000000",
        "A0000000554953542E434F4D", "A0000005591010FFFFFFFF8900000100",
        "A0000005591010FFFFFFFF8900000200", "A0000005591010FFFFFFFF8900000300"
    };
    static final String[] APDUS = {
        "00CA4F00", "00CA5A00", "00CA7F6800", "00CA7F2100", "00CA7F2200",
        "00CA5F5000", "00CA9F7F00", "00CAE100", "00CAE200", "00CAE300",
        "00CAFF00", "00CAFFFF", "80CA9F7F2D", "00CA7F680100", "00CA4F0000"
    };
    public void onCreate(Bundle state) {
        super.onCreate(state);
        new Handler(Looper.getMainLooper()).postDelayed(this::finish, 55000);
        new Thread(this::probe, "yesmodem-euicc").start();
    }
    void probe() {
        try {
            final Object lock = new Object();
            SEService service = new SEService(this, r -> new Handler(Looper.getMainLooper()).post(r),
                    () -> { synchronized(lock) { lock.notifyAll(); } });
            synchronized(lock) {
                long end = System.currentTimeMillis() + 4000;
                while (!service.isConnected() && System.currentTimeMillis() < end) lock.wait(200);
            }
            for (Reader reader : service.getReaders()) {
                if (!reader.getName().equals("SIM1")) continue;
                Log.i(TAG, "reader=" + reader.getName());
                Session session = reader.openSession();
                for (String aid : AIDS) {
                    try {
                        Channel channel = session.openLogicalChannel(ProbeActivity.hexToBytes(aid));
                        if (channel == null) { Log.i(TAG, aid + " NULL"); continue; }
                        Log.i(TAG, aid + " OPEN " + ProbeActivity.bytesToHex(channel.getSelectResponse()));
                        for (String apdu : APDUS) {
                            try {
                                Log.i(TAG, aid + " " + apdu + " -> "
                                    + ProbeActivity.bytesToHex(channel.transmit(ProbeActivity.hexToBytes(apdu))));
                            } catch (Throwable t) { Log.i(TAG, aid + " " + apdu + " ! " + t); }
                        }
                        channel.close();
                    } catch (Throwable t) { Log.i(TAG, aid + " ! " + t); }
                }
                session.close();
            }
            service.shutdown();
        } catch (Throwable t) { Log.e(TAG, "top " + t, t); }
    }
}
