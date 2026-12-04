package com.gt6recomp.trackeditor;

import android.Manifest;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Build;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Looper;

import java.io.File;
import java.io.FileWriter;
import java.io.IOException;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.TimeZone;

/** Records a drive to a GPX file, with a notification, so it carries on with the screen off. */
public class GpsService extends Service implements LocationListener {
    static final String STOP = "stop";
    private static final String CHANNEL = "drive";

    static volatile boolean running;
    static volatile int points;
    static volatile double metres;
    static volatile String error = "";

    private FileWriter out;
    private File part;
    private Location last;
    private final SimpleDateFormat utc = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss'Z'", Locale.US);

    static File folder(android.content.Context c) {
        File f = new File(c.getFilesDir(), "drives");
        f.mkdirs();
        return f;
    }

    @Override public IBinder onBind(Intent i) { return null; }

    @Override public int onStartCommand(Intent i, int flags, int id) {
        if (i != null && STOP.equals(i.getAction())) { stopSelf(); return START_NOT_STICKY; }
        if (running) return START_NOT_STICKY;
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL, "Recording a drive", NotificationManager.IMPORTANCE_LOW));
        Intent stop = new Intent(this, GpsService.class).setAction(STOP);
        Intent open = new Intent(this, MainActivity.class);
        Notification n = new Notification.Builder(this, CHANNEL)
            .setContentTitle("Recording a drive")
            .setContentText("GT6 Track Editor is logging your position.")
            .setSmallIcon(R.drawable.ic_launcher)
            .setOngoing(true)
            .setContentIntent(PendingIntent.getActivity(this, 0, open, PendingIntent.FLAG_IMMUTABLE))
            .addAction(new Notification.Action.Builder(null, "Stop", PendingIntent.getService(this, 1, stop, PendingIntent.FLAG_IMMUTABLE)).build())
            .build();
        try {
            if (Build.VERSION.SDK_INT >= 29) startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION);
            else startForeground(1, n);
            if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) != PackageManager.PERMISSION_GRANTED) throw new SecurityException("no location permission");
            String name = new SimpleDateFormat("yyyy-MM-dd_HH-mm-ss", Locale.US).format(new Date());
            part = new File(folder(this), "drive_" + name + ".part");
            out = new FileWriter(part);
            out.write("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<gpx version=\"1.1\" creator=\"GT6 Track Editor\" xmlns=\"http://www.topografix.com/GPX/1/1\">\n<trk><trkseg>\n");
            utc.setTimeZone(TimeZone.getTimeZone("UTC"));
            points = 0; metres = 0; last = null; error = "";
            running = true;
            LocationManager lm = getSystemService(LocationManager.class);
            lm.requestLocationUpdates(LocationManager.GPS_PROVIDER, 1000L, 0f, this, Looper.getMainLooper());
        } catch (Exception e) {
            error = "Couldn't start recording: " + e.getMessage();
            running = false;
            stopSelf();
        }
        return START_NOT_STICKY;
    }

    @Override public void onLocationChanged(Location l) {
        if (out == null || (l.hasAccuracy() && l.getAccuracy() > 60)) return;  // too rough to draw a road from
        try {
            StringBuilder b = new StringBuilder();
            b.append(String.format(Locale.US, "<trkpt lat=\"%.7f\" lon=\"%.7f\">", l.getLatitude(), l.getLongitude()));
            if (l.hasAltitude()) b.append(String.format(Locale.US, "<ele>%.1f</ele>", l.getAltitude()));
            b.append("<time>").append(utc.format(new Date(l.getTime()))).append("</time></trkpt>\n");
            out.write(b.toString());
            out.flush();
            if (last != null) metres += last.distanceTo(l);
            last = l;
            points++;
        } catch (IOException e) { error = "Couldn't write the recording: " + e.getMessage(); }
    }

    @Override public void onDestroy() {
        running = false;
        try { getSystemService(LocationManager.class).removeUpdates(this); } catch (Exception e) { }
        try {
            if (out != null) {
                out.write("</trkseg></trk>\n</gpx>\n");
                out.close();
                if (points > 0) part.renameTo(new File(part.getParent(), part.getName().replace(".part", ".gpx")));
                else part.delete();
            }
        } catch (IOException e) { error = "Couldn't finish the recording: " + e.getMessage(); }
        out = null;
        super.onDestroy();
    }

    // Needed on older Android versions, where these aren't default methods.
    @Override public void onProviderEnabled(String p) { }
    @Override public void onProviderDisabled(String p) { }
    @Override public void onStatusChanged(String p, int s, Bundle b) { }
}
