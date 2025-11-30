const express = require('express');  
const path = require('path'); // 引入path模块来处理文件路径  
const app = express();  
const PORT = process.env.PORT || 8081;  
  
// 设置静态文件目录  
app.use(express.static('public'));  
  
// 路由处理：根路由 - 首页
app.get('/', (req, res) => {
    res.sendFile(path.join(__dirname, 'public/home.html'));
});

// 拉流播放页
app.get('/player', (req, res) => {
    res.sendFile(path.join(__dirname, 'public/player.html'));
});

// 推流发布页
app.get('/publish', (req, res) => {
    res.sendFile(path.join(__dirname, 'public/publish.html'));
});

// WebRTC 拉流播放页
app.get('/relay-player', (req, res) => {
    res.sendFile(path.join(__dirname, 'public/relay-player.html'));
});

// WebRTC 推流发布页
app.get('/relay-publish', (req, res) => {
    res.sendFile(path.join(__dirname, 'public/relay-publish.html'));
});
  
// 启动服务器  
app.listen(PORT, () => {  
    console.log(`Server is running on http://localhost:${PORT}`);  
});
