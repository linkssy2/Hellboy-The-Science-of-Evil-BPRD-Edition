using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Imaging;

namespace HellboyLauncher
{
    internal sealed partial class Launcher
    {
        // Angular ink lettering based on the disc title. Draw once at 2x so
        // the rough edges and ink flecks stay still when the menu moves.
        static ImageSource Lettering()
        {
            var letters = Geometry.Parse(
                "M0,0 H74 L65,14 V66 L90,63 V14 L79,0 H133 L124,14 V159 L90,177 V93 L65,96 V143 L31,161 V30 Z " +
                "M138,0 H221 L210,25 H170 V59 L209,54 202,81 170,86 V123 L216,101 207,133 137,168 V22 L128,15 Z " +
                "M226,0 H278 L260,20 V110 L301,90 293,125 226,158 V19 L218,14 Z " +
                "M283,0 H357 L336,21 V102 L378,81 371,116 302,149 V24 Z " +
                "M362,0 H425 C473,0 481,40 449,58 C490,76 465,113 437,125 L380,151 V20 Z " +
                "M412,24 V54 C441,46 441,21 412,24 Z M412,77 V108 C450,93 440,68 412,77 Z " +
                "M471,78 C471,14 558,14 558,78 C558,143 471,143 471,78 Z " +
                "M501,78 C501,110 528,110 528,78 C528,46 501,46 501,78 Z " +
                "M460,0 H522 L552,39 573,0 H628 L589,66 V152 L555,171 V66 L514,23 H481 Z");
            var drawing = new DrawingVisual();
            using (var dc = drawing.RenderOpen())
            {
                dc.PushTransform(new ScaleTransform(2, 2));
                dc.PushTransform(new TranslateTransform(12, 9));
                var black = new Pen(Brushes.Black, 13) { LineJoin = PenLineJoin.Round };
                var red = new SolidColorBrush(Color.FromRgb(155, 21, 12));
                var edge = new Pen(red, 2) { LineJoin = PenLineJoin.Round };
                dc.PushTransform(new TranslateTransform(0,10));
                dc.DrawGeometry(Brushes.Black, black, letters);
                dc.Pop();
                dc.DrawGeometry(Brushes.Black, black, letters);
                for (int i = 8; i > 0; i -= 2)
                {
                    dc.PushTransform(new TranslateTransform(.24*i,i));
                    dc.DrawGeometry(red, edge, letters);
                    dc.Pop();
                }
                dc.DrawGeometry(new LinearGradientBrush(Color.FromRgb(255,238,197),Color.FromRgb(228,165,96),90),
                    new Pen(Brushes.Black, 2.4) { LineJoin=PenLineJoin.Round }, letters);
                dc.PushClip(letters);
                var rng = new Random(197);
                var ink = new SolidColorBrush(Color.FromArgb(164, 45, 11, 6));
                for (int i = 0; i < 5000; ++i)
                {
                    var p = new Point(rng.NextDouble()*628, rng.NextDouble()*177);
                    double size = Math.Pow(rng.NextDouble(),5)*1.45+.2;
                    dc.DrawEllipse(ink, null, p, size, size*.68);
                    if (i%31==0) dc.DrawLine(new Pen(ink, size*.75), p, p + new Vector(5, -8));
                }
            }
            var bitmap = new RenderTargetBitmap(1304,416,96,96,PixelFormats.Pbgra32);
            bitmap.Render(drawing);
            bitmap.Freeze();
            return bitmap;
        }

        void LoadTitle()
        {
            using (var icon = typeof(Launcher).Assembly.GetManifestResourceStream("HellboyLauncher.Icon"))
                Find<Image>("Badge").Source = Window.Icon = BitmapFrame.Create(icon, BitmapCreateOptions.None, BitmapCacheOption.OnLoad);
            try
            {
                using (var art = File.OpenRead(Path.Combine(Runtime.PayloadDir, "Cathedral.png")))
                    Find<Image>("Cathedral").Source = BitmapFrame.Create(art, BitmapCreateOptions.None, BitmapCacheOption.OnLoad);
            }
            catch (Exception error)
            {
                Trace.TraceWarning("Using plain background. {0}", error.Message);
            }
            Find<Image>("Wordmark").Source = Lettering();
            var ash = Find<Canvas>("Ash");
            var rng = new Random(92);
            for (int i = 0; i < 90; i++)
            {
                double x = rng.NextDouble() * 515;
                var spark = new System.Windows.Shapes.Ellipse {
                    Width = 1 + rng.NextDouble()*2, Height = 2 + rng.NextDouble()*3,
                    Fill = i % 4 == 0 ? Brushes.Bisque : Brushes.OrangeRed, Opacity = 0,
                    RenderTransform = new TranslateTransform(), Tag = 5 + rng.NextDouble()*9
                };
                Canvas.SetLeft(spark, i % 2 == 0 ? x : 1280 - x);
                Canvas.SetTop(spark, 655 + rng.NextDouble()*40);
                ash.Children.Add(spark);
            }
        }

        void Motion()
        {
            bool contrast = SystemParameters.HighContrast;
            Find<Image>("Cathedral").Opacity = contrast ? .10 : 1;
            bool active = !closed && !running && Window.IsActive && Window.WindowState != WindowState.Minimized &&
                page == "Home" && Toggle("Reduce").IsChecked != true && SystemParameters.ClientAreaAnimation && !contrast;
            if (moving == active) return;
            moving = active;
            var rng = new Random(144);
            foreach (FrameworkElement spark in Find<Canvas>("Ash").Children)
            {
                var shift = (TranslateTransform)spark.RenderTransform;
                if (!active)
                {
                    shift.BeginAnimation(TranslateTransform.XProperty,null);
                    shift.BeginAnimation(TranslateTransform.YProperty,null);
                    spark.BeginAnimation(UIElement.OpacityProperty,null);
                    continue;
                }
                var duration = TimeSpan.FromSeconds((double)spark.Tag);
                var offset = TimeSpan.FromSeconds(-duration.TotalSeconds*rng.NextDouble());
                var rise = new DoubleAnimation(0, -rng.Next(155,530), duration);
                var wind = new DoubleAnimation(0, rng.Next(-55,90), duration);
                var fade = new DoubleAnimationUsingKeyFrames { Duration = duration };
                fade.KeyFrames.Add(new LinearDoubleKeyFrame(0,KeyTime.FromPercent(0)));
                fade.KeyFrames.Add(new LinearDoubleKeyFrame(.94,KeyTime.FromPercent(.22)));
                fade.KeyFrames.Add(new LinearDoubleKeyFrame(0,KeyTime.FromPercent(1)));
                foreach (var a in new Timeline[]{rise,wind,fade})
                {
                    a.RepeatBehavior = RepeatBehavior.Forever;
                    a.BeginTime = offset;
                    Timeline.SetDesiredFrameRate(a, 30);
                }
                shift.BeginAnimation(TranslateTransform.XProperty,wind);
                shift.BeginAnimation(TranslateTransform.YProperty,rise);
                spark.BeginAnimation(UIElement.OpacityProperty,fade);
            }
        }
    }
}
