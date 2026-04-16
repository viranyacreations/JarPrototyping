const express = require('express');
const http = require('http');
const { Server } = require('socket.io');
const path = require('path');

const app = express();
const server = http.createServer(app);
const io = new Server(server);

app.use(express.json());
app.use(express.static('public'));

io.on('connection', (socket) => {
  console.log('✨ Dashboard client connected');
});

const readings = [];
const alerts = [];

app.post('/reading', (req, res) => {
  const payload = req.body;
  payload.receivedAt = new Date().toISOString();
  readings.push(payload);
  
  console.log('[READING]', payload);
  const result = io.emit('reading', payload); // Push to dashboard
  console.log('  >> WebSocket emit reading:', result ? 'Success' : 'Failed');
  
  res.json({ status: 'ok', received: payload });
});

app.post('/alert', (req, res) => {
  const payload = req.body;
  payload.receivedAt = new Date().toISOString();
  alerts.push(payload);
  
  console.log('[ALERT]', payload);
  const result = io.emit('alert', payload); // Push to dashboard
  console.log('  >> WebSocket emit alert:', result ? 'Success' : 'Failed');
  
  res.json({ status: 'alert received', received: payload });
});

app.get('/status', (req, res) => {
  const lastReading = readings[readings.length - 1] || null;
  res.json({ lastReading, alertCount: alerts.length });
});

app.get('/', (req, res) => {
  res.sendFile(path.join(__dirname, 'public', 'index.html'));
});

const port = process.env.PORT || 3000;
server.listen(port, () => {
  console.log(`\n🚀 SmartJar Dashboard live at http://localhost:${port}`);
  console.log(`📡 WebSocket server active and waiting for Wokwi...\n`);
});
