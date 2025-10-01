const express = require('express');  
const path = require('path'); // 引入path模块来处理文件路径  
const app = express();  
const PORT = process.env.PORT || 3000;  
  
// 设置静态文件目录  
app.use(express.static('public'));  
  
// 路由处理：根路由  
app.get('/', (req, res) => {  
    // 由于设置了静态文件目录，实际上可以直接通过浏览器访问/index.html  
    // 但这里为了演示，我们还是显式地发送文件  
    res.sendFile(path.join(__dirname, 'public/index.html'));  
});  
  
// 如果你的应用中还有其他HTML页面，你可以这样添加路由  
// 例如，对于/about页面  
app.get('/about', (req, res) => {  
    // 假设public目录下有一个about.html文件  
    res.sendFile(path.join(__dirname, 'public/about.html'));  
});  
  
// 启动服务器  
app.listen(PORT, () => {  
    console.log(`Server is running on http://localhost:${PORT}`);  
});
